// The core's melodies (square wave) and her voice (Opus packs) -> I2S -> ES8311 -> speaker amp; and the
// microphone back the other way for her routine questions and TV test mode.
// Codec and I2S setup follow Waveshare's 15_ES8311 example for this board (which also echoes the mic).
#include <Arduino.h>
#include <ESP_I2S.h>
#include <Wire.h>
#include <math.h>
#include <atomic>
#include "es8311.h"
#include "opus.h"
#include "audio.h"
#include "vad.h"
#include "store.h"
#include "../../core/unicorn.h"

static const int I2S_MCK = 16, I2S_BCK = 9, I2S_WS = 45, I2S_DO = 8, I2S_DI = 10, PA_EN = 46;
static const int RATE = 16000;
static const int VOLUME = 70;              // codec volume 0-100: a toy, not a party speaker
static const int16_t AMP = 2500;           // square-wave amplitude out of 32767
// the microphone: PGA gain (Waveshare's example uses 3 of 0..7 = 18 dB) and the voice-activity detector
// 30 dB, measured on the board: at 18 dB a voice from across the desk reached only ~-50 dBFS (below the
// detector's floor); at 30 dB the room sits near -50 dBFS and speech at -35..-25 dBFS, with headroom to clip
static const es8311_mic_gain_t MIC_GAIN = ES8311_MIC_GAIN_30DB;
// After the mic powers up the ADC needs ~300 ms to settle (first frames 5-10x the room's level, measured):
// measured as the room, they pushed the detector's threshold to its cap and no answer was ever heard.
static const int SETTLE_FRAMES = 15;
static const int FRAME = 320;              // 20 ms
static const int REC_MAX_MS = 7500;         // (when speech starts and stops: vad.h); + PREROLL under net.cpp's 8 s
static const int PREROLL = 15 * FRAME;     // 300 ms kept from before the first word
static const int REC_SAMPLES = RATE * REC_MAX_MS / 1000 + PREROLL;

// fw/data/voice.bin (tools/voice.py), linked in by board_build.embed_files
extern const uint8_t voice_bin[] asm("_binary_data_voice_bin_start");
extern const uint8_t voice_bin_end[] asm("_binary_data_voice_bin_end");
extern const uint8_t letters_bin[] asm("_binary_data_letters_bin_start");   // fw/data/letters.bin, the same way
extern const uint8_t letters_bin_end[] asm("_binary_data_letters_bin_end");

struct Cue { int16_t sfx, line, clip; uint8_t lang; uint32_t hush; };
// audio_routine_stop() counts up: a routine clip queued (or playing) under an older count is not said (any more)
static std::atomic<uint32_t> hush{0};
static volatile bool song_on;             // a holiday song plays: taps' little tunes do not cut it short
static I2SClass i2s;
static QueueHandle_t cues;
static volatile bool playing;
static es8311_handle_t codec;
static int level = -1;
static OpusDecoder* dec;
static SemaphoreHandle_t msg_mx;           // the voice message: held while it plays and while a new one is copied in
static uint8_t* msg_pack;                  // PSRAM, AUDIO_MESSAGE_MAX
static uint32_t msg_len;

// The speaker amp needs a moment after PA_EN before it passes sound: without this lead-in of silence her
// first syllable was lost (heard on the board). Paid once: the amp then stays on AMP_HOLD_MS after the last
// sound, so a tap's click right after another (feeding, a game) is not 150 ms late (also heard).
static const int AMP_WAKE_MS = 150;
static const uint32_t AMP_HOLD_MS = 10000;
static bool amp_on;
static uint32_t amp_until;
static void play_note(int hz, int ms);

static void amp_up() {                     // audio task
    if (!amp_on) { digitalWrite(PA_EN, HIGH); amp_on = true; play_note(0, AMP_WAKE_MS); }
}

static void amp_down_later() { play_note(0, 30); amp_until = millis() + AMP_HOLD_MS; }   // silence flushed out

static void amp_off() { if (amp_on) { digitalWrite(PA_EN, LOW); amp_on = false; } }

static void play_note(int hz, int ms) {
    static int16_t buf[2 * 128];           // 128 stereo frames
    int frames = RATE * ms / 1000;
    int period = hz ? RATE / hz : 0;
    int phase = 0;
    while (frames > 0) {
        int n = frames < 128 ? frames : 128;
        for (int i = 0; i < n; i++) {
            int16_t v = 0;
            if (period) {
                // short linear fade at the end of each note avoids clicks between notes
                int left = frames - i;
                int16_t amp = left < 160 ? (int16_t)(AMP * left / 160) : AMP;
                v = (phase < period / 2) ? amp : (int16_t)-amp;
                if (++phase >= period) phase = 0;
            }
            buf[2 * i] = buf[2 * i + 1] = v;
        }
        i2s.write((uint8_t*)buf, n * 4);
        frames -= n;
    }
}

// One clip of a pack: its Opus packets decoded straight at 16 kHz (libopus, fixed point); a newer cue cuts
// her short. pack_clip() has checked the whole clip, so a damaged pack (an SD card) plays nothing.
// gen: a routine clip's hush count (it stops when audio_routine_stop() moves on), -1 for her other lines
static bool say(const uint8_t* bin, uint32_t len, int lang, int index, int64_t gen = -1) {
    up::Clip c;
    if (!dec || !up::pack_clip(bin, len, lang, index, &c)) return false;
    opus_decoder_ctl(dec, OPUS_RESET_STATE);
    playing = true;
    amp_up();                              // the amp wakes on silence, not on her first syllable
    static int16_t pcm[960], st[2 * 960];  // up to 60 ms per packet (ours are 20 ms)
    uint32_t skip = c.pre_skip / 3, left = c.samples, spent = 0;   // pre-skip counts at 48 kHz
    const uint8_t* p;
    int n;
    while (left && !uxQueueMessagesWaiting(cues) && (gen < 0 || gen == hush) && (n = up::ogg_packet(&c, &p)) > 0) {
        uint32_t t0 = micros();
        int got = opus_decode(dec, p, n, pcm, 960, 0);
        spent += micros() - t0;
        if (got < 0) break;                // a broken packet: stop there
        uint32_t from = skip < (uint32_t)got ? skip : got;
        skip -= from;
        uint32_t use = got - from < left ? got - from : left;
        left -= use;
        for (uint32_t i = 0; i < use; i++) st[2 * i] = st[2 * i + 1] = pcm[from + i];
        i2s.write((uint8_t*)st, use * 4);
    }
    amp_down_later();
    playing = false;
    // measured on the board: decoding time against the length of speech (CPU share of the audio task)
    Serial.printf("voice: %lu ms of speech decoded in %lu ms\n", (unsigned long)(c.samples / 16),
                  (unsigned long)(spent / 1000));
    return true;
}

static bool speak(const Cue& c) {
    Pack pk;
    if (c.clip >= up::R_CLIPS)             // one of the parents' own routines: custom.bin
        return c.hush != hush || (store_custom(nullptr, nullptr, &pk) && say(pk.data, pk.len, 0, c.clip - up::R_CLIPS, c.hush));
    if (c.clip >= 0) return c.hush != hush || (store_pack(PACK_ROUTINES, &pk) && say(pk.data, pk.len, 0, c.clip, c.hush));
    if (!c.line) return false;
    int named = c.lang == up::LANG_TR ? up::name_line(c.sfx, c.line) : -1;   // her name: Turkish only
    if (named >= 0 && store_pack(PACK_NAMES, &pk) && say(pk.data, pk.len, 0, named)) return true;
    return say(voice_bin, (uint32_t)(voice_bin_end - voice_bin), c.lang, c.line - 1);
}

// ---- listening ----------------------------------------------------------------------------------

// A request (up::LK_*, -1 = none) waits in `pending` while a capture runs in `active`: a question that becomes
// due during a TV level check is recorded right after it, never dropped.
static std::atomic<int> pending{-1};
static volatile int active = -1;
static volatile bool cancelled, started, heard_ready;
static uint8_t* rec;                       // PSRAM: a WAV header, then up to REC_SAMPLES samples
static Heard heard;

static void wav_header(uint8_t* h, uint32_t samples) {
    uint32_t bytes = samples * 2;
    auto put32 = [&](int o, uint32_t v) { h[o] = v; h[o + 1] = v >> 8; h[o + 2] = v >> 16; h[o + 3] = v >> 24; };
    memcpy(h, "RIFF", 4); put32(4, 36 + bytes); memcpy(h + 8, "WAVEfmt ", 8); put32(16, 16);
    h[20] = 1; h[21] = 0; h[22] = 1; h[23] = 0; put32(24, RATE); put32(28, RATE * 2); h[32] = 2; h[33] = 0; h[34] = 16; h[35] = 0;
    memcpy(h + 36, "data", 4); put32(40, bytes);
}

// one 20 ms frame of the microphone (the codec's ADC is the left slot: checked, the right one reads 0), and its RMS
int audio_mic_slot = 0;                    // bench: which I2S slot is the microphone

static int mic_frame(int16_t* out) {
    static int16_t st[2 * FRAME];
    size_t got = i2s.readBytes((char*)st, sizeof st);
    int n = (int)(got / 4);
    int64_t sum = 0;
    for (int i = 0; i < n; i++) { out[i] = st[2 * i + audio_mic_slot]; sum += (int32_t)out[i] * out[i]; }
    for (int i = n; i < FRAME; i++) out[i] = 0;
    return n ? (int)sqrtf((float)sum / n) : 0;
}

static int db_of(float rms) { return rms < 1 ? -90 : (int)lroundf(20.0f * log10f(rms / 32768.0f)); }

static void record(int kind) {
    int16_t* pcm = (int16_t*)(rec + 44);
    int16_t frame[FRAME];
    i2s_channel_enable(i2s.rxChan());      // the microphone's half of I2S only while listening
    for (int k = 0; k < SETTLE_FRAMES && !cancelled; k++) mic_frame(frame);   // the ADC settling: thrown away
    // 100 ms of the room, straight after her question. Kept as the first frames of the recording (the ring
    // before speech, the start of a TV sample): a child who answers at once speaks into them, and throwing them
    // away cut the start of her "evet" (Whisper then heard "tı tı tı", or nothing at all: seen on the board).
    int room[VAD_ROOM_FRAMES];
    for (int k = 0; k < VAD_ROOM_FRAMES; k++) room[k] = mic_frame(kind == up::LK_LEVEL ? frame : pcm + k * FRAME);
    if (kind <= up::LK_OPEN) started = true;   // the ear shows for her question's own recording only
    Heard h = {kind, false, -90, 0, rec, 44};
    uint32_t n = kind == up::LK_LEVEL ? 0 : VAD_ROOM_FRAMES * FRAME;
    if (kind == up::LK_LEVEL) {            // about a second: the level, and how much of it was loud
        float sum = 0;
        int loud = 0;
        for (int k = 0; k < 50 && !cancelled; k++) {
            int r = mic_frame(frame);
            sum += (float)r * r;
            loud += db_of(r) >= up::TV_LEVEL_DB;
        }
        h.db = db_of(sqrtf(sum / 50));
        h.loud_pct = loud * 2;
    } else if (kind == up::LK_TV) {        // five seconds, as they are
        for (int k = VAD_ROOM_FRAMES; k < 250 && !cancelled; k++) { mic_frame(pcm + n); n += FRAME; }
        h.speech = true;
    } else {                               // her question's answer: wait for speech, stop after a pause
        Vad v = vad_begin(room);           // from the first frame on, her answer counts as speech
        for (int k = 0; k < VAD_ROOM_FRAMES && !h.speech; k++)   // already answering in the room frames: they
            h.speech = vad_step(v, room[k]) == VAD_START;         // stay, in order, as the start (n < PREROLL)
        while (!cancelled) {
            int16_t* at = h.speech ? pcm + n : pcm + (n % PREROLL);   // before speech: a 300 ms ring
            int step = vad_step(v, mic_frame(at));
            n += FRAME;
            if (step == VAD_END) break;    // a pause after speech, or nothing said
            if (step == VAD_START) {       // speech: the ring, in order, becomes the start
                int keep = n < (uint32_t)PREROLL ? n : PREROLL, head = n % PREROLL;
                static int16_t tmp[PREROLL];
                for (int i = 0; i < keep; i++) tmp[i] = pcm[(head + PREROLL - keep + i) % PREROLL];
                memcpy(pcm, tmp, keep * 2);
                n = keep;
                h.speech = true;
            } else if (h.speech && n + FRAME > (uint32_t)REC_SAMPLES) break;
        }
        if (!h.speech) n = 0;
    }
    i2s_channel_disable(i2s.rxChan());
    wav_header(rec, n);
    h.len = 44 + n * 2;
    heard = h;                             // (the task then marks it ready, once `active` is clear)
}

static void audio_task(void*) {
    Cue c;
    for (;;) {
        if (xQueueReceive(cues, &c, pdMS_TO_TICKS(50)) != pdTRUE) {
            if (amp_on && (int32_t)(millis() - amp_until) >= 0) amp_off();   // quiet for a while: amp off
            int kind = pending;            // after what she said, and once the last result was taken (rec is reused)
            if (kind >= 0 && rec && !heard_ready) {
                active = kind;             // busy before pending clears: audio_sleep() must not see a gap here
                if (pending.compare_exchange_strong(kind, -1)) {
                    amp_off();             // no amp hiss in her answer
                    cancelled = false; record(kind); active = -1; heard_ready = !cancelled;
                } else active = -1;
            }
            continue;
        }
        if (c.sfx == up::SFX_SONG_BAYRAM || c.sfx == up::SFX_SONG_MIDSUMMER) {   // the private clip, else the tune
            Pack pk;
            up::Clip probe;
            int idx = c.sfx == up::SFX_SONG_BAYRAM ? 0 : 1;
            song_on = true;
            bool clip = store_pack(PACK_SONGS, &pk) && up::pack_clip(pk.data, pk.len, 0, idx, &probe) &&
                        say(pk.data, pk.len, 0, idx);
            if (!clip && c.sfx == up::SFX_SONG_BAYRAM) Serial.println("song: no songs.bin clip 0, nothing to play");
            if (clip || c.sfx == up::SFX_SONG_BAYRAM) { song_on = false; continue; }   // Midsommar: the tune below
        }
        if (c.sfx == up::SFX_MESSAGE) {    // the parents' voice message: that clip or nothing
            if (msg_mx && xSemaphoreTake(msg_mx, 0) == pdTRUE) {
                if (msg_len) say(msg_pack, msg_len, 0, 0);
                xSemaphoreGive(msg_mx);
            }
            continue;
        }
        if (c.sfx == up::SFX_SAY) {        // a letter's sound or a spelling word: that clip or nothing
            if (c.clip >= 0) say(letters_bin, (uint32_t)(letters_bin_end - letters_bin), 0, c.clip);
            continue;
        }
        if (speak(c)) continue;
        int count = 0;
        const up::Note* notes = up::melody(c.sfx, &count);
        if (!count) continue;
        playing = true;
        amp_up();                          // speaker amp on only around sounds
        for (int i = 0; i < count; i++) {
            if (uxQueueMessagesWaiting(cues)) break;   // a newer cue cuts this one short
            play_note(notes[i].hz, notes[i].ms);
        }
        amp_down_later();
        playing = false;
        song_on = false;
    }
}

// The codec's whole setup: at boot, and again after every audio_sleep() (es8311_init starts with a reset).
static bool codec_setup() {
    const es8311_clock_config_t clk = {
        .mclk_inverted = false,
        .sclk_inverted = false,
        .mclk_from_mclk_pin = true,
        .mclk_frequency = RATE * 256,
        .sample_frequency = RATE,
    };
    if (es8311_init(codec, &clk, ES8311_RESOLUTION_16, ES8311_RESOLUTION_16) != ESP_OK) return false;
    es8311_sample_frequency_config(codec, clk.mclk_frequency, clk.sample_frequency);
    es8311_voice_volume_set(codec, level == 2 ? 0 : level == 1 ? VOLUME * 2 / 3 : VOLUME, NULL);
    es8311_microphone_config(codec, false);   // the analog mic, as in Waveshare's example
    es8311_microphone_gain_set(codec, MIC_GAIN);
    audio_mic(false);                      // powered up only while listening
    return true;
}

static bool codec_awake = true;            // false: suspended and MCLK stopped (audio_sleep)
static uint32_t codec_woke_at;             // the audio task takes a cue off the queue a moment before it is
static const uint32_t CODEC_GRACE_MS = 3000;   // "playing" (her pack is looked up first): no sleep in between
static void (*codec_rail)(bool on);        // the codec's analog supply (AVDD + the mic): main.cpp's AXP2101 ALDO1
void audio_set_rail(void (*rail)(bool on)) { codec_rail = rail; }
static const int CODEC_REGS = 0x46;
static uint8_t boot_regs[CODEC_REGS];      // bench: the registers as the first setup left them

static int codec_read(uint8_t reg) {
    Wire.beginTransmission(ES8311_ADDRRES_0);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0 || Wire.requestFrom((uint8_t)ES8311_ADDRRES_0, (uint8_t)1) != 1) return -1;
    return Wire.read();
}

// bench: which registers differ from the first setup (after a sleep and a wake there should be none)
void audio_codec_check() {
    Serial.printf("CODEC awake=%d diff:", codec_awake);
    for (int r = 0; r < CODEC_REGS; r++) {
        int v = codec_read(r);
        if (v != boot_regs[r]) Serial.printf(" %02X:%02X>%02X", r, boot_regs[r], v & 0xFF);
    }
    Serial.println();
}

static void codec_write(uint8_t reg, uint8_t v) {
    Wire.beginTransmission(ES8311_ADDRRES_0);
    Wire.write(reg);
    Wire.write(v);
    Wire.endTransmission();
}

// Between sounds the codec is suspended and I2S stops (no MCLK): its analog side idled at a few mA all day
// and all night. Only once the amp is off (audio_busy() covers its 10 s hold), so no pop reaches the speaker.
// The register sequence is esp-adf's es8311_suspend(). Main task only (I2C).
void audio_sleep() {
    if (!codec || !codec_awake || audio_busy() || millis() - codec_woke_at < CODEC_GRACE_MS) return;
    codec_write(0x32, 0x00);               // DAC volume 0
    codec_write(0x17, 0x00);               // ADC volume 0
    codec_write(0x0E, 0xFF);               // PGA, ADC modulator off
    codec_write(0x12, 0x02);               // DAC off
    codec_write(0x14, 0x00);
    codec_write(0x0D, 0xFA);               // analog circuits, VMID off
    codec_write(0x15, 0x00);
    codec_write(0x37, 0x08);
    codec_write(0x45, 0x01);               // (0x01 is also its value after setup: nothing to undo on wake)
    i2s_channel_disable(i2s.txChan());
    if (codec_rail) codec_rail(false);     // AVDD and the analog mic off too: the setup starts from a reset anyway
    codec_awake = false;
}

// Before any sound or recording: I2S (MCLK) back, then the codec set up again (~3 ms of I2C).
static void audio_wake() {
    codec_woke_at = millis();              // also when awake already: a new cue restarts the grace
    if (!codec || codec_awake) return;
    if (codec_rail) { codec_rail(true); delay(2); }   // the LDO up before the codec is set up
    i2s_channel_enable(i2s.txChan());
    codec_awake = true;
    if (!codec_setup()) Serial.println("ES8311: no answer after sleep");
}

bool audio_begin() {
    pinMode(PA_EN, OUTPUT);
    digitalWrite(PA_EN, LOW);
    i2s.setPins(I2S_BCK, I2S_WS, I2S_DO, I2S_DI, I2S_MCK);
    if (!i2s.begin(I2S_MODE_STD, RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO, I2S_STD_SLOT_BOTH))
        return false;
    i2s_channel_disable(i2s.rxChan());     // the microphone's DMA runs only while listening
    es8311_handle_t es = es8311_create(0, ES8311_ADDRRES_0);
    if (!es) return false;
    codec = es;
    if (!codec_setup()) { codec = nullptr; return false; }
    for (int r = 0; r < CODEC_REGS; r++) boot_regs[r] = (uint8_t)codec_read(r);
    int err = 0;
    dec = opus_decoder_create(RATE, 1, &err);   // ~18 KB; libopus' scratch (120 KB) goes to PSRAM on first use
    if (err != OPUS_OK) { dec = nullptr; Serial.println("opus decoder: no memory"); }
    rec = (uint8_t*)ps_malloc(44 + REC_SAMPLES * 2);
    cues = xQueueCreate(1, sizeof(Cue));
    msg_pack = (uint8_t*)ps_malloc(AUDIO_MESSAGE_MAX);
    msg_mx = xSemaphoreCreateMutex();
    // 16 KB: libopus keeps its big buffers on a heap scratch (NONTHREADSAFE_PSEUDOSTACK), not this stack
    xTaskCreatePinnedToCore(audio_task, "audio", 16384, NULL, 2, NULL, 0);
    return true;
}

// ES8311 REG0E: bit 6 powers down the PGA, bit 5 the ADC modulator (VERIFY against the datasheet on the
// board: 0x02 is es8311_init's "everything on"). Main task only: it is an I2C write.
void audio_mic(bool on) {
    if (!codec) return;
    if (on) audio_wake();
    else if (!codec_awake) return;         // suspended: the mic is off already (0x62 would undo part of it)
    uint8_t v = on ? 0x02 : 0x62;
    Wire.beginTransmission(ES8311_ADDRRES_0);
    Wire.write(0x0E);
    Wire.write(v);
    Wire.endTransmission();
}

void audio_mic_gain(int g) { if (codec) es8311_microphone_gain_set(codec, (es8311_mic_gain_t)g); }   // bench

bool audio_message(const uint8_t* pack, uint32_t len) {
    if (!msg_pack || !msg_mx || len > AUDIO_MESSAGE_MAX || xSemaphoreTake(msg_mx, 0) != pdTRUE) return false;
    memcpy(msg_pack, pack, len);
    msg_len = len;
    xSemaphoreGive(msg_mx);
    return true;
}

void audio_level(int l) {                  // parent setting: 0 normal, 1 low, 2 off
    if (l == level || !codec) return;
    level = l;
    if (l == 2) {                          // off now: drop what is queued and silence what plays
        if (cues) xQueueReset(cues);
        es8311_voice_volume_set(codec, 0, NULL);
        return;
    }
    es8311_voice_volume_set(codec, l == 0 ? VOLUME : VOLUME * 2 / 3, NULL);
}

void audio_play(int sfx, int line, int lang, int clip) {
    if (level == 2 || !cues || (!sfx && !line && clip < 0)) return;
    if (song_on && !line && clip < 0) return;   // a tap's tune under the song: dropped (her words still cut it)
    audio_wake();
    Cue c = {(int16_t)sfx, (int16_t)line, (int16_t)clip, (uint8_t)lang, hush.load()};
    xQueueOverwrite(cues, &c);
}

void audio_listen(int kind) {
    audio_wake();
    started = false;
    pending = kind;
}

void audio_listen_cancel() { pending = -1; cancelled = true; }
void audio_routine_stop() { hush++; }
bool audio_listening() { return pending >= 0 || active >= 0; }

bool audio_listen_started() {
    if (!started) return false;
    started = false;
    return true;
}

bool audio_heard(Heard* out) {
    if (!heard_ready) return false;
    heard_ready = false;
    *out = heard;
    return true;
}

bool audio_busy() {
    return playing || amp_on || audio_listening() || heard_ready || (cues && uxQueueMessagesWaiting(cues));   // (no light sleep under a warm amp: a pop)
}
