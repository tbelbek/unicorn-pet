// Game rules: needs decay over powered time, care actions, a star-popping mini-game, petting,
// an egg that hatches, and the cosmetic life around it (idle wandering, particles).
// The unicorn never dies: low needs only change her face.
#include "unicorn.h"

namespace up {

static int clamp(int v) { return v < 0 ? 0 : v > MAX_STAT ? MAX_STAT : v; }

static u32 fnv(const u8* p, u32 n) {
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void copy(u8* dst, const u8* src, u32 n) {
    for (u32 i = 0; i < n; i++) dst[i] = src[i];
}

static u32 xorshift(u32& x) {
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return x;
}

u32 Game::random() { return xorshift(rng); }
u32 Game::crandom() { return xorshift(crng); }      // cosmetic only: never changes stats

void Game::init(u32 seed) {
    u8* raw = (u8*)this;
    for (u32 i = 0; i < sizeof(Game); i++) raw[i] = 0;
    m_level = 1;                           // sums to 10 first (she knows them)
    rng = seed ? seed : 0x9E3779B9u;
    crng = (rng ^ 0xA5A5A5A5u) | 1;
    s.version = SAVE_VERSION;
    s.character = (u8)(random() % 4);
    for (int i = 0; i < NSTATS; i++) s.stat[i] = 8000;
    s.bed10 = BED_DEFAULT10;
    s.wake10 = WAKE_DEFAULT10;
    s.wake_we10 = WAKE_WE_DEFAULT10;
    scene = SC_EGG_PICK;                   // first: choose one of four eggs
    screen_on = 1;
    dirty = 1;
    facing = 1;
    idle_next = 3000;
}

bool Game::load(const u8* data, u32 len) {
    // Older saves are prefixes of the current layout: copy what they have, zero the rest.
    if (!data || len < 1) return false;
    u32 size = data[0] == 1 ? SAVE_V1_SIZE : data[0] == 2 ? SAVE_V2_SIZE : data[0] == 3 ? SAVE_V3_SIZE
             : data[0] == 4 ? SAVE_V4_SIZE : data[0] == 5 ? SAVE_V5_SIZE : data[0] == 6 ? SAVE_V6_SIZE
             : data[0] == 7 ? SAVE_V7_SIZE : data[0] == 8 ? SAVE_V8_SIZE : data[0] == 9 ? SAVE_V9_SIZE : data[0] == 10 ? SAVE_V10_SIZE
             : data[0] == 11 ? SAVE_V11_SIZE : data[0] == 12 ? SAVE_V12_SIZE
             : data[0] == SAVE_VERSION ? SAVE_SIZE : 0;
    if (!size || len < size) return false;
    u32 check;
    copy((u8*)&check, data + size - 4, 4);
    if (fnv(data, size - 4) != check) return false;
    Save tmp;
    for (u32 i = 0; i < SAVE_SIZE; i++) ((u8*)&tmp)[i] = 0;
    copy((u8*)&tmp, data, size - 4);
    if (data[0] < 5) { tmp.birth_flags = BIRTH_CHOSEN; tmp.accessory = ACC_NONE; tmp.last_treat = 0; }
    if (data[0] < 7) { tmp.bed10 = BED_DEFAULT10; tmp.wake10 = WAKE_DEFAULT10; tmp.tricks_seen = 0; }
    if (data[0] < 8) tmp.wake_we10 = WAKE_WE_DEFAULT10;   // v7's spare byte was 0; the routine starts afresh
    if (data[0] < 9) {                     // Q_BATH went in at bit 11: Q_HAPPY (and r_done's morning hello) move up
        auto up = [](u16 v) { return (u16)((v & 0x7FF) | (v >> 11) << 12); };
        tmp.old_r_asked = up(tmp.old_r_asked); tmp.old_r_done = up(tmp.old_r_done); tmp.cfg_dirty_hi = up(tmp.cfg_dirty_hi);
    }
    if (data[0] < 10) {                    // v10: 32-bit masks (the questions after Q_HAPPY); the hello bit moves to Q_COUNT
        tmp.r_asked = tmp.old_r_asked & 0x1FFFu;
        tmp.q_off = tmp.cfg_dirty_hi & 0x1FFFu;
        tmp.cfg_dirty_hi = 0;
        tmp.r_done = (tmp.old_r_done & 0x1FFFu) | (u32)(tmp.old_r_done >> 13 & 1) << Q_COUNT;
    }
    if (data[0] >= 10 && data[0] < 13)     // v13: the parents' own routines took bits 20..27; the hello moves up
        tmp.r_done = (tmp.r_done & ((1u << 20) - 1)) | (tmp.r_done >> 20 & 1) << Q_COUNT;
    tmp.old_r_asked = tmp.old_r_done = 0;
    if (tmp.away_act >= ACT_COUNT) tmp.away_act = ACT_NONE;   // (a cosmetic: never a reason to lose the save)
    if (tmp.look > 4) tmp.look = 0;        // (the same)
    if (tmp.lamp > 3) tmp.lamp = 0;
    tmp.opts &= (u8)~32;                   // the removed TV test: its switch and its day
    tmp.old_tv_day = 0;
    if (tmp.kid_bday && kid_date(2000 + (tmp.kid_bday >> 9), tmp.kid_bday >> 5 & 15, tmp.kid_bday & 31) != tmp.kid_bday)
        tmp.kid_bday = 0;                  // (not a real day: no party, the page can send it again)
    if (!(tmp.life_flags & LIFE_UTC_AWAY)) tmp.away_until = 0;   // a local-time deadline: count powered time
    tmp.version = SAVE_VERSION;
    if (tmp.accessory >= ACC_COUNT || (tmp.birth_flags & ~BIRTH_CHOSEN) || tmp.last_treat > TREAT_COUNT)
        return false;
    if (tmp.character > 3 || tmp.care_days > CARE_DAYS_MAX || tmp.milestones >> MILESTONES) return false;
    if (tmp.volume > VOL_OFF) return false;   // indexes the settings' volume names
    if (tmp.muted) { tmp.volume = VOL_OFF; tmp.muted = 0; }   // the old child mute is now the parent's "off"
    if (tmp.bed10 >= 144 || tmp.wake10 >= 144 || tmp.tricks_seen > TRICKS || tmp.lang >= LANG_COUNT) return false;
    for (int t = 0; t < 3; t++) if ((tmp.min_ones >> 4 * t & 15) > 9) return false;
    if (tmp.min_ones >> 12 || tmp.wake_we10 >= 144 || tmp.r_asked >> Q_COUNT || tmp.r_done >> (Q_COUNT + 1) || tmp.q_off >> Q_COUNT ||
        tmp.cfg_dirty >> 16) return false;
    for (int i = 0; i < 13 + (int)(sizeof tmp.r_ans_x / 2) + C_SLOTS; i++) {   // the 12 slots, Q_BATH's, the newer ones', the parents'
        int x = i - 13 - (int)(sizeof tmp.r_ans_x / 2);
        u16 a = i < 12 ? tmp.r_ans[i] : i == 12 ? tmp.r_ans_bath : x < 0 ? tmp.r_ans_x[i - 13] : tmp.r_ans_c[x];
        if (a >> 11 > ANS_TAP_NO || (a & 2047) >= 1440) return false;
    }
    for (int i = 0; i < HOL_MAX; i++) if (tmp.hol[i][0] > tmp.hol[i][1]) return false;
    for (int i = 0; i < NSTATS; i++) if (tmp.stat[i] > MAX_STAT) return false;
    s = tmp;
    play_ms = (u32)s.play_s * 1000;
    away_ms = (u32)s.away_s * 1000;
    go(!s.hatched ? ((s.birth_flags & BIRTH_CHOSEN) ? SC_EGG : SC_EGG_PICK)
                  : (s.away_s || s.away_until) ? SC_AWAY : SC_HOME);           // no power-cut shortcut
    screen_on = 1;
    treat = (u8)(s.last_treat ? s.last_treat - 1 : 0);   // the snack picker starts on her last one
    sync_away();                           // with an RTC, the time she was off counts too
    if (scene == SC_HOME) greet();         // switched on: hello again
    Cal c = today();                       // a question asked just before a power cut: the gap still holds
    if (c.known) r_last = c.day * 1440u + c.minute;
    return true;
}

// civil date from days since 2000-01-01 (H. Hinnant's civil_from_days, shifted to 2000-03-01 eras)
Cal calendar(u32 t) {
    Cal c = {0, 0, 0, 0, 0, 0, 0};
    if (!t) return c;
    u32 d = t / 86400;
    c.day = (u16)(d > 65534 ? 65534 : d);
    c.minute = (u16)(t % 86400 / 60);
    c.wday = (u8)((d + 5) % 7);            // 2000-01-01 was a Saturday
    u32 e = d + 10957 + 719468;            // days since 0000-03-01 (Unix epoch is 719468, 2000 is +10957)
    u32 era = e / 146097, doe = e - era * 146097;
    u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    u32 mp = (5 * doy + 2) / 153;
    c.mday = (u8)(doy - (153 * mp + 2) / 5 + 1);
    c.month = (u8)(mp < 10 ? mp + 3 : mp - 9);
    c.year = (u16)(yoe + era * 400 + (c.month <= 2));
    c.known = 1;
    return c;
}

void Game::set_wall(u32 local_s, bool calendar, u32 utc) {
    if (want_clock) return;                // a parent's new time is waiting for the RTC write (F_CLOCK)
    wall_s = local_s;
    u32 now = utc ? utc : local_s;
    if (now && utc_s && now < utc_s) s.away_until = 0;   // the clock went back: count the break's own time
    utc_s = now;
    cal_ok = calendar;
    if (!calendar) routine_check();        // her questions need a trusted clock
    sync_away();
}

// While she is out and both a return time and a wall clock are known, the clock decides.
// A clock that went backwards (RTC lost power and restarted) is not trusted: fall back to
// counting powered time from what was left.
void Game::sync_away() {
    if ((scene != SC_AWAY && !(scene == SC_ASK && r_back == SC_AWAY)) || !s.away_until || !utc_s) return;   // (or asking from it)
    if (utc_s + break_ms() / 1000 < s.away_until) { s.away_until = 0; return; }
    u32 left = utc_s >= s.away_until ? 0 : (s.away_until - utc_s) * 1000;
    if (left != away_ms) { away_ms = left; dirty = 1; }
}

u32 Game::save(u8* out) const {
    Save tmp = s;
    bool out_now = scene == SC_LEAVE || scene == SC_AWAY || (scene == SC_ASK && r_back == SC_AWAY);   // (asking from her break)
    tmp.away_s = (u16)(scene == SC_LEAVE ? break_ms() / 1000 : out_now ? (away_ms + 999) / 1000 : 0);
    tmp.play_s = (u16)(play_ms / 1000 > 65535 ? 65535 : play_ms / 1000);
    tmp.away_until = !out_now ? 0 : scene == SC_LEAVE ? (utc_s ? utc_s + break_ms() / 1000 : 0) : s.away_until;
    tmp.life_flags |= LIFE_UTC_AWAY;
    tmp.check = fnv((const u8*)&tmp, SAVE_SIZE - 4);
    copy(out, (const u8*)&tmp, SAVE_SIZE);
    return SAVE_SIZE;
}

void Game::set_stat(int i, int v) {
    if (i >= 0 && i < NSTATS) { s.stat[i] = (u16)clamp(v); dirty = 1; }
}

// What she says with each sound (V_NONE: just the tune). Some calls pass their own line.
static const u8 VOICE_OF[SFX_COUNT] = {
    V_NONE, V_NONE, V_HELLO, V_YUM, V_PLAY, V_BATH, V_SLEEPY, V_AWAKE, V_TIRED,   // NONE TAP HATCH .. REFUSE
    V_NONE, V_GIGGLE, V_NONE, V_YAY, V_BYE, V_NONE, V_HELLO,                      // INFO PET POP CHEER BYE KNOCK HELLO
    V_NONE, V_NONE, V_NONE, V_NONE, V_NONE, V_PRETTY, V_NONE, V_REST,              // NOTE1-3 CHOOSE LAND DRESS ECHO CHARGE
    V_NONE, V_NONE, V_NONE, V_NONE, V_NONE};                                        // the songs, SAY, MESSAGE
enum { VOICE_GAP_MS = 1500, VOICE_REPEAT_MS = 8000 };   // never over each other; the same line not again soon

void Game::cue(int id, int line) {
    sfx = (u8)id;
    int v = line >= 0 ? line : VOICE_OF[id];
    if (v == V_NONE) return;
    u32 ago = voice_at ? since(voice_at) : 0xFFFFFFFFu, same = voice_line_at[v] ? since(voice_line_at[v]) : 0xFFFFFFFFu;
    if (ago < VOICE_GAP_MS || same < VOICE_REPEAT_MS) return;   // a tickle is not a speech
    voice = (u8)v;
    voice_at = voice_line_at[v] = stamp();
}

int Game::take_sfx(int* line, int* clip) {
    bool q = quiet();
    int id = q ? (int)SFX_NONE : (int)sfx;
    if (line) *line = q ? (int)V_NONE : (int)voice;
    if (clip) *clip = q ? -1 : sfx == SFX_SAY ? (lclip ? lclip - 1 : -1) : sfx == SFX_MESSAGE ? (int)msg_say : !rclip ? -1 : rclip - 1;
    sfx = voice = 0;
    rclip = lclip = 0;
    return id;
}

void Game::go(u8 sc) {
    scene = sc;
    scene_ms = anim_ms = 0;
    frame = 0;
    dirty = 1;
    if (sc == SC_AWAY) away_next();
    idle_act = IDLE_NONE;
    visitor = 0;                           // the butterfly flies off; its schedule restarts at home
    visit_due = 0;
    greeting = 0;
    party = 0;
    standing = 0;
    memory_at = 0;                         // a picture that was floating up starts again at home
    static const u8 DID_BY_SCENE[] = {0, 0, 0, DID_FEED, 0, DID_WASH, 0, 0, 0, DID_STARS, 0, 0, 0, 0, 0, 0, 0,
                                      DID_MUSIC, DID_CLOUD, DID_DRESS, 0, 0, 0, 0, DID_CLOUD};   // indexed by Scene (a balloon ride: a sky dream)
    if (sc < sizeof DID_BY_SCENE) did |= DID_BY_SCENE[sc];
}

void Game::hatch() {
    screen_on = 1;                         // never hatch in the dark: this is the big moment
    idle_ms = 0;
    s.hatched = 1;
    want_save = 1;
    Cal c = today();                       // her birthday, if the clock knows the date
    if (c.known) { s.hatch_day = c.day; s.party_year = (u8)(c.year - 2000); touched(K_HATCH_DAY); }
    go(SC_HATCH);
    cue(SFX_HATCH);
    burst(P_CONFETTI, SCREEN_W / 2, 230, 10);
    burst(P_STAR, SCREEN_W / 2, 230, 4);
    hint_pet = 1;                          // a hand shows how to pet her until she is petted
}

void Game::start_leave() {                 // a friend comes by; she says goodbye and goes out
    go(SC_LEAVE);
    want_save = 1;                         // saved now: a power cut during the goodbye skips no break
    cue(SFX_BYE);
    facing = 1;
}

void Game::press(int item) {               // a menu button dips and pops back (render)
    press_item = (u8)item;
    press_end = clock_ms + PRESS_MS;
}

int Game::recommended() const {
    const u16* v = s.stat;
    if (bedtime() == BED_DROWSY) return MENU_SLEEP;   // bedtime: the moon button bounces
    if (v[HUNGER] < NEED_LOW) return MENU_FEED;
    if (v[ENERGY] < NEED_LOW) return MENU_SLEEP;
    if (v[CLEAN] < NEED_LOW) return MENU_WASH;
    if (v[HAPPY] < NEED_LOW) return MENU_PLAY;
    return -1;
}

int Game::phase() const {
    Cal c = today();
    if (!c.known) return PH_DAY;
    if (c.minute >= NIGHT_MIN || c.minute < MORNING_MIN) return PH_NIGHT;
    return c.minute >= EVENING_MIN ? PH_EVENING : PH_DAY;
}

// After a real break (or on power-up) she says hello: a stretch by day, a yawn at night, and a
// picture of the snack you last shared. Purely cosmetic: no needs, no screen time, no sound.
void Game::greet() {
    greeting = 1;
    greet_end = clock_ms + GREET_MS;
    idle_act = IDLE_NONE;
    dirty = 1;
}

// The first care of a new day (feed, wash, pet, tuck-in) puts a picture in her album. No streaks:
// skipped days cost nothing. A clock that went backwards just restarts the count from today.
void Game::remember() {
    Cal c = today();
    bool welcome_due = s.seen_day && c.day >= s.seen_day + REUNION_DAYS;   // check_life() greets first
    if (c.known && c.day > s.seen_day && !welcome_due) s.seen_day = c.day;
    if (!c.known || c.day == s.memory_day) return;
    bool first = c.day > s.memory_day || !s.memory_day;
    s.memory_day = c.day;
    if (!first) return;
    if (s.care_days < CARE_DAYS_MAX) s.care_days++;
    memory_new = 1;
    memory_at = 0;
    album_unseen = 1;
    want_save = 1;
}

int Game::stage() const {
    int d = s.care_days;
    return d >= STORYKEEPER_DAYS ? STAGE_STORYKEEPER : d >= GROWN_DAYS ? STAGE_GROWN
         : d >= YOUNG_DAYS ? STAGE_YOUNG : STAGE_FOAL;
}

//                                     hum bow twirl dance rainbow bubbles juggle balance magic show
const u16 TRICK_DAYS[TRICKS] =        {  3,  5,    7,   14,     21,     30,    45,     60,  100,  200};
const u16 TRICK_MS[TRICKS] =          {1200, 1000, 1200, 1600, 1600,  1400,  1600,   1800, 1400, 2400};
const u8 TRICK_CALM[TRICKS] =         {  1,  1,    0,    0,      1,      1,     1,      0,    1,    0};

int Game::tricks() const {
    int n = 0;
    while (n < TRICKS && s.care_days >= TRICK_DAYS[n]) n++;
    return n;
}

u16 kid_date(int year, int month, int day) {
    static const u8 DAYS[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = year % 4 == 0 && (year % 100 || year % 400 == 0);
    if (year < 2000 || year > 2127 || month < 1 || month > 12 || day < 1 || day > DAYS[month - 1] ||
        (month == 2 && day == 29 && !leap)) return 0;
    return (u16)((year - 2000) << 9 | month << 5 | day);
}

void Game::check_poll() {
    if (plugged || wifi_busy()) { polling = 0; return; }   // on USB the link stays anyway
    if (polling) {
        if (since(poll_at) >= POLL_TRY_MS) { polling = 0; if (poll_fails < POLL_BACKOFF_MAX) poll_fails++; }
        return;
    }
    bool lit_now = screen_on && !poll_lit;
    poll_lit = screen_on;
    if (!lit_now || bedtime() != BED_NONE) return;
    if (poll_fails && poll_at && since(poll_at) < (u32)POLL_AWAY_MS << (poll_fails - 1)) return;   // away from home
    polling = 1;
    poll_at = stamp();
}

bool Game::mail(int m) const {
    if (scene != SC_HOME || !screen_on || party || panel) return false;
    if (m == MAIL_VOICE) return msgs[0].id;
    if (m == MAIL_HEARTS) return hearts_id && !hearts_seen;
    return m == MAIL_PHOTO && photos[0].id;
}

int Game::mail_row(int m) const {
    if (!mail(m)) return -1;
    int row = 0;
    for (int k = 0; k < m; k++) row += mail(k);
    return row;
}

int Game::mail_at(int x, int y) const {
    if (x < MAIL_X0 || x > MAIL_X1 || y < MAIL_Y0) return -1;
    for (int m = 0; m < MAIL_COUNT; m++)
        if (int r = mail_row(m); r >= 0 && y < MAIL_Y0 + (r + 1) * MAIL_H) return y >= MAIL_Y0 + r * MAIL_H ? m : -1;
    return -1;
}

void Game::hearts_arrived(u16 id, u16 n) {
    if (!id || !n || id == hearts_id) return;
    bool knock = !hearts_id || hearts_seen;   // more on top of unopened ones: just a bigger count
    hearts_id = id;
    hearts_n = n;
    hearts_seen = 0;
    dirty = 1;
    if (knock && scene == SC_HOME && screen_on && !bedtime() && !party) cue(SFX_KNOCK);
}

const Photo* Game::photo(u16 id) const {
    for (const Photo& p : photos) if (id && p.id == id) return &p;
    return 0;
}

bool Game::unheard() const {
    for (const VoiceMsg& m : msgs) if (m.id && !m.played) return true;
    return false;
}

bool Game::unseen() const {
    for (const Photo& p : photos) if (p.id && !p.seen) return true;
    return false;
}

void Game::photo_arrived(u16 id, const u16* px, bool seen) {
    id &= PHOTO_ID_MAX;
    if (!id || !px || photo(id)) return;
    bool knock = !seen && !unseen();       // several at once (or on top of unopened ones): one knock
    if (photo_open && photo_open == photos[PHOTOS - 1].id) photo_open = 0;   // the oldest falls off: back to the gallery
    for (int i = PHOTOS - 1; i > 0; i--) photos[i] = photos[i - 1];
    photos[0].px = px;
    photos[0].id = id;
    photos[0].hearts = 0;
    photos[0].seen = seen;
    dirty = 1;
    if (knock && scene == SC_HOME && screen_on && !bedtime() && !party) cue(SFX_KNOCK);
}

void Game::message_arrived(u16 id, const char* by, bool played) {
    id &= MSG_ID_MAX;
    if (!id) return;
    for (const VoiceMsg& m : msgs) if (m.id == id) return;
    if (s.msg_id == (id | MSG_PLAYED)) played = true;   // heard, and the listener did not get to know before a restart
    bool knock = !played && !unheard();
    for (int i = VOICES - 1; i > 0; i--) msgs[i] = msgs[i - 1];
    VoiceMsg& m = msgs[0];
    m.id = id;
    m.played = played;
    int n = 0;
    for (; by && by[n] && n < BY_MAX - 1; n++) m.by[n] = by[n];   // (the listener cuts it at a whole character)
    m.by[n] = 0;
    dirty = 1;
    if (knock && scene == SC_HOME && screen_on && !bedtime() && !party) cue(SFX_KNOCK);   // knock knock: something came
}

void Game::show_panel(u8 p) {
    panel = p;
    photo_open = 0;
    panel_at = panel_opened = stamp();
    dirty = 1;
}

int Game::panel_item(int x, int y) const {
    if (panel == PANEL_VOICES)
        for (int i = 0; i < VOICES; i++) {
            int y0 = ROW_Y0 + i * (ROW_H + ROW_GAP);
            if (msgs[i].id && x >= ROW_X0 && x < ROW_X1 && y >= y0 && y < y0 + ROW_H) return i;
        }
    if (panel == PANEL_PHOTOS)
        for (int i = 0; i < PHOTOS; i++) {
            int x0 = BOX_X0 + i % 3 * BOX_DX, y0 = BOX_Y0 + i / 3 * BOX_DY;
            if (photos[i].id && x >= x0 && x < x0 + BOX_W && y >= y0 && y < y0 + BOX_H) return i;
        }
    return -1;
}

// The list of voice messages, the gallery, or a photo of it on the whole screen. The house or a button goes one back.
void Game::panel_input(int type, int x, int y) {
    bool touch = type == IN_TOUCH;
    if (!touch && type != IN_SELECT && type != IN_NEXT) return;
    if (touch && since(panel_opened) < 300) return;   // the bounce of the tap that opened it
    panel_at = stamp();                    // it stays open while she taps
    dirty = 1;
    if (!touch || (x >= HOUSE_X0 && y <= HOUSE_Y1)) {
        show_panel(photo_open ? PANEL_PHOTOS : PANEL_NONE);
        cue(SFX_TAP);
        return;
    }
    if (photo_open) {                      // a tap is a heart for the parents
        for (Photo& p : photos) if (p.id == photo_open && p.hearts < PHOTO_HEARTS_MAX) p.hearts++;
        burst(P_HEART, x, y, 3);
        cue(SFX_POP);
        return;
    }
    int i = panel_item(x, y);
    if (i < 0) return;
    if (panel == PANEL_PHOTOS) {
        photo_open = photos[i].id;
        photos[i].seen = 1;                // the listener hears it with the next status
        panel_opened = stamp();
        cue(SFX_CHEER);
        return;
    }
    msg_say = msgs[i].id;
    cue(SFX_MESSAGE);                      // the board plays it (again, as often as she likes)
    if (quiet()) return;                   // no sound: not heard yet
    msgs[i].played = 1;                    // the listener tells the parents
    u16 heard = (u16)(msg_say | MSG_PLAYED);
    if (s.msg_id != heard) { s.msg_id = heard; want_save = 1; }
}

bool Game::kid_birthday() const {          // today is the child's birthday (29 February: the 28th in other years)
    Cal c = today();
    if (!c.known || !s.kid_bday || (s.kid_bday >> 9) + 2000 > c.year) return false;
    int m = s.kid_bday >> 5 & 15, d = s.kid_bday & 31;
    bool leap = c.year % 4 == 0 && (c.year % 100 || c.year % 400 == 0);
    if (m == 2 && d == 29 && !leap) d = 28;
    return c.month == m && c.mday == d;
}

int Game::kid_age() const {
    Cal c = today();
    return c.known && s.kid_bday ? c.year - 2000 - (s.kid_bday >> 9) : 0;
}

int Game::years() const {
    Cal h = calendar(s.hatch_day * 86400u);
    return h.known && s.party_year + 2000 > h.year ? s.party_year + 2000 - h.year : 0;
}

// Life events, checked at home when nothing else is showing. One celebration at a time; the
// rest wait for the next quiet moment. Each is marked done as it starts, so a reboot never
// repeats it, and a long absence never piles them up: one welcome, one birthday, one milestone.
void Game::check_life() {
    if (party || greeting || memory_new || petting) return;
    Cal c = today();
    if (c.known && s.hatched && !s.hatch_day) {   // an older unicorn: today becomes her birthday
        s.hatch_day = c.day;
        s.life_flags |= LIFE_ADOPTED;
        touched(K_HATCH_DAY);
        s.party_year = (u8)(c.year - 2000);
        want_save = 1;
    }
    u8 kind = PARTY_NONE, arg = 0;
    if (kid_birthday() && s.kid_year != c.year - 2000 && screen_on && !bedtime()) {   // the child's day comes first
        s.kid_year = (u8)(c.year - 2000);
        party = PARTY_KID;
        party_arg = 0;                     // 1 once she has said it, after the song
        party_end = clock_ms + KID_PARTY_MS;
        idle_act = IDLE_NONE;
        want_save = 1;
        cue(SFX_SONG_BIRTHDAY);
        burst(P_CONFETTI, SCREEN_W / 2 + pet_x, 150, 8);
        return;
    }
    if (c.known && s.seen_day && c.day >= s.seen_day + REUNION_DAYS) {
        kind = PARTY_REUNION;
        for (int i = 0; i < NSTATS; i++) if (s.stat[i] < REUNION_NEED) s.stat[i] = REUNION_NEED;   // a gift
        s.seen_day = c.day;
    } else if (c.known && s.hatch_day && c.year - 2000 > s.party_year) {
        Cal h = calendar(s.hatch_day * 86400u);
        int hm = h.month, hd = h.mday;
        bool leap = c.year % 4 == 0 && (c.year % 100 || c.year % 400 == 0);
        if (hm == 2 && hd == 29 && !leap) hd = 28;
        if (c.month > hm || (c.month == hm && c.mday >= hd)) {   // on or after the day: one party
            kind = PARTY_BIRTHDAY;
            s.party_year = (u8)(c.year - 2000);
        }
    }
    if (!kind) {
        static const u16 DAYS[MILESTONES] = {YOUNG_DAYS, GROWN_DAYS, STORYKEEPER_DAYS, 365};
        for (int k = MILESTONES - 1; k >= 0; k--)   // only the biggest one reached, the rest are marked
            if (s.care_days >= DAYS[k] && !(s.milestones & (1 << k))) {
                kind = PARTY_MILESTONE;
                arg = (u8)k;
                s.milestones |= (u8)((2 << k) - 1);
                break;
            }
    }
    if (!kind) return;
    party = kind;
    party_arg = arg;
    party_end = clock_ms + (kind == PARTY_MILESTONE ? MILESTONE_MS : PARTY_MS);
    idle_act = IDLE_NONE;
    want_save = 1;
    cue(kind == PARTY_REUNION ? SFX_HELLO : SFX_CHEER,
        kind == PARTY_REUNION ? V_MISSED : kind == PARTY_BIRTHDAY ? V_BIRTHDAY : V_GREW);
    burst(kind == PARTY_BIRTHDAY ? P_CONFETTI : kind == PARTY_REUNION ? P_HEART : P_STAR,
          SCREEN_W / 2 + pet_x, 150, 6);
}

int Game::album() const {                  // every book holds 12 days; old books stay as they were
    int n = (int)s.care_days - (int)book * ALBUM_PICS;
    return n < 0 ? 0 : n > ALBUM_PICS ? ALBUM_PICS : n;
}

int Game::garden(int pot) const {          // pot 1 grows on the book's days 1-4, pot 2 on 5-8, pot 3 on 9-12
    int st = album() - 4 * pot;
    return st < 0 ? 0 : st > 4 ? 4 : st;
}

// Tonight's dreams: the first is something she did today (if anything), the others anything at
// all, never the same twice in a night. Chosen once, at bedtime, with the cosmetic RNG.
void Game::plan_dreams() {
    u8 pool[D_COUNT];
    int n = 0;
    for (int k = 0; k < DREAM_FROM_DAY; k++) if (did & (1 << k)) pool[n++] = (u8)k;
    for (int i = 0; i < DREAMS; i++) {
        if (i > 0 || !n) {                 // anything she has dreamt of before, or might
            n = 0;
            for (int k = 0; k < D_COUNT; k++) {
                bool used = false;
                for (int j = 0; j < i; j++) used |= dreams[j] == k;
                if (!used && (k != D_FLOWERS || s.care_days >= 2)) pool[n++] = (u8)k;
            }
        }
        dreams[i] = pool[crandom() % n];
    }
    did = 0;                               // a new day starts after this sleep
}

int Game::dream_ms() const {
    if (scene != SC_SLEEP || !tucked_in() || standing || scene_ms < DREAM_FIRST_MS) return -1;
    u32 t = (scene_ms - DREAM_FIRST_MS) % DREAM_EVERY_MS;
    return t < DREAM_MS ? (int)t : -1;
}

int Game::dream() const {                  // a dream every 8 s while someone is looking
    if (dream_ms() < 0) return 0;
    u32 k = (scene_ms - DREAM_FIRST_MS) / DREAM_EVERY_MS;
    return k < DREAMS ? 1 + dreams[k] : 0;   // three dreams a night, then just sleep
}

void Game::come_back() {                   // she walks in from the left
    s.away_until = 0;
    s.away_act = ACT_NONE;
    go(SC_RETURN);
    pet_x = -300;
    facing = 1;
    cue(SFX_HELLO);
}

// Every look at the away screen shows another game with her friends: never the same one twice running.
// Now and then she watches a match: by day (10:00 to the evening), with a trusted clock, at most once in
// MATCH_GAP_MS of screen time, and likelier at weekends.
bool Game::match_due() {
    Cal c = today();
    if (!c.known || c.minute < 10 * 60 || c.minute >= 21 * 60 || bedtime()) return false;
    if (match_at && since(match_at) < MATCH_GAP_MS) return false;
    return crandom() % 100 < (c.wday >= 5 ? 40u : 15u);
}

void Game::away_next() { away_pick = (u8)((away_pick + 1 + crandom() % (AWAY_PICKS - 1)) % AWAY_PICKS); }

void Game::wake() {
    if (scene == SC_SLEEP && bed_locked()) return;   // the night belongs to sleep: only morning wakes her
    go(plugged && !screen_on ? SC_LOUNGE : SC_HOME);   // dark, on the charger: straight back to the lounger
    if (screen_on) cue(SFX_WAKE);          // waking by herself in the dark wakes nobody else
}

// Rested enough to get up by herself: never during the night window.
bool Game::rested() const {
    return scene == SC_SLEEP && scene_ms >= TUCK_MS && s.stat[ENERGY] >= MAX_STAT && !bed_locked();
}

int Game::bedtime() const {
    Cal c = today();
    int bed = clock_min(T_BED), up = wake_min(), m = c.minute;   // later wake-up at weekends and on holidays
    if (!c.known || (s.opts & OPT_NO_BEDTIME) || bed == up) return BED_NONE;
    bool night = bed < up ? m >= bed && m < up : m >= bed || m < up;
    if (!night) return BED_NONE;
    return (m - bed + 1440) % 1440 < DROWSY_MIN ? BED_DROWSY : BED_SLEEP;
}

// Falls asleep by herself: on her feet if she was up and about, else lying down (her quilt over her).
void Game::doze(bool on_her_feet) {
    sleep_ms = 0;
    napped = 0;
    pet_x = 0;
    facing = 1;
    go(SC_SLEEP);
    standing = on_her_feet;
    tucked = 1;
    tuck_ms = 0;
    plan_dreams();
    if (screen_on) cue(SFX_SLEEP);
}

// Every simulation step, from the wall clock (the platform's input), dark fast-forward included.
void Game::check_bedtime() {
    int b = bedtime();
    bool first = !bed_seen && today().known;
    if (today().known) bed_seen = 1;
    if (scene == SC_SLEEP && night_sleep && b == BED_NONE && today().known) {   // good morning
        night_sleep = 0;
        go(plugged && !screen_on ? SC_LOUNGE : SC_HOME);   // dark, on the charger: onto the lounger
        if (screen_on) { if (!routines_on()) cue(SFX_WAKE, V_MORNING); greet(); }   // (the routine says hello)
        return;
    }
    if (scene == SC_SETTINGS && back_scene == SC_SLEEP && b != BED_NONE) back_night = 1;   // night fell meanwhile
    night_sleep = scene == SC_SLEEP && b != BED_NONE;
    // switched on in the drowsy hour (a power cut at 19:40 after she had gone to bed): straight back to sleep,
    // not an hour of play first
    if (b != BED_SLEEP && !(first && b == BED_DROWSY && scene == SC_HOME)) return;
    if (scene == SC_HOME && !party) { greeting = 0; doze(!first); }   // up past bedtime: asleep on her feet
    else if (scene == SC_LOUNGE) doze(false);                          // on the lounger: just lies back
    else if (scene == SC_TOYS || scene == SC_GAME || scene == SC_MUSIC || scene == SC_CLOUD || scene == SC_DRESS ||
             scene == SC_MARBLE || scene == SC_BALLOON || scene == SC_FEED || scene == SC_ALBUM || scene == SC_INFO ||
             scene == SC_MATH || scene == SC_PAIRS || scene == SC_LETTER || scene == SC_SPELL || scene == SC_VOLLEY)
        doze(true);                        // still playing at sleep time: the game ends, she nods off where she stands
}

Mood Game::mood() const {
    const u16* v = s.stat;
    if (v[HUNGER] < NEED_LOW) return M_HUNGRY;
    if (v[ENERGY] < NEED_LOW) return M_SLEEPY;
    if (v[CLEAN] < NEED_LOW || v[HAPPY] < NEED_LOW) return M_SAD;
    if (v[HUNGER] >= 7000 && v[HAPPY] >= 7000 && v[ENERGY] >= 7000 && v[CLEAN] >= 7000) return M_HAPPY;
    return M_IDLE;
}

int Game::messes() const {
    if (!s.hatched) return 0;
    int c = s.stat[CLEAN];
    return c < 1000 ? 3 : c < 1800 ? 2 : c < NEED_LOW ? 1 : 0;
}

int Game::particles() const {
    int n = 0;
    for (int i = 0; i < NPART; i++) n += part[i].kind != P_NONE;
    return n;
}

// ---- particles -----------------------------------------------------------------------------

void Game::burst(int kind, int x, int y, int n) {
    static const u8 LIFE[] = {0, 14, 6, 20, 8, 10, 16, 6, 14};
    if (calm()) n = (n + 1) / 2;
    for (int k = 0; k < n; k++) {
        int slot = 0;                      // free slot, else the one closest to expiring
        for (int i = 0; i < NPART; i++) {
            if (part[i].kind == P_NONE) { slot = i; break; }
            if (part[i].life < part[slot].life) slot = i;
        }
        Part& p = part[slot];
        p.kind = (u8)kind;
        int spread = kind == P_HEART ? 28 : 10;           // hearts fan out so each one reads
        p.x = (i16)(x + (int)(crandom() % (2 * spread + 1)) - spread);
        p.y = (i16)(y + (int)(crandom() % 11) - 5);
        p.vx = (i8)((int)(crandom() % 7) - 3);
        switch (kind) {
        case P_HEART:    p.vy = (i8)-(2 + (int)(crandom() % 2)); p.vx = (i8)(p.vx / 2); break;
        case P_BUBBLE:   p.vy = (i8)-(1 + (int)(crandom() % 2)); break;
        case P_CRUMB:    p.vy = (i8)-(1 + (int)(crandom() % 3)); break;
        case P_CONFETTI: p.vy = (i8)-(3 + (int)(crandom() % 4)); break;
        case P_RING:     p.vx = 0; p.vy = 0; p.x = (i16)x; p.y = (i16)y; break;
        case P_NOTE:     p.vy = -2; p.vx = (i8)(p.vx / 2); break;   // a sung note floats up
        default:         p.vy = (i8)((int)(crandom() % 7) - 4); break;
        }
        p.life = LIFE[kind];
        p.col = (u8)(crandom() % 7);
    }
    dirty = 1;
}

// ---- mini-game -----------------------------------------------------------------------------

void Game::spawn_target(int i, int y) {
    int x = 62 + i * 122 + (int)(crandom() % 41) - 20;
    tgt[i].x = (i16)(x < 44 ? 44 : x > SCREEN_W - 44 ? SCREEN_W - 44 : x);
    tgt[i].y = (i16)y;
    tgt[i].vy = (i8)-(4 + (int)(crandom() % 3));
    tgt[i].alive = 1;
}

bool Game::visible(int i) const { return tgt[i].alive && tgt[i].y < SCREEN_H - 20; }

int Game::highest_visible() const {
    int best = -1;
    for (int i = 0; i < GAME_TARGETS; i++)
        if (visible(i) && (best < 0 || tgt[i].y < tgt[best].y)) best = i;
    return best;
}

void Game::pop(int i) {
    if (i < 0 || i >= GAME_TARGETS || !tgt[i].alive) return;
    if (score < 99) score++;
    burst(P_RING, tgt[i].x, tgt[i].y, 1);
    burst(P_SPARKLE, tgt[i].x, tgt[i].y, 2);
    burst(P_CONFETTI, tgt[i].x, tgt[i].y, 3);
    cue(SFX_POP);
    spawn_target(i, SCREEN_H - 10 + (int)(crandom() % 30));   // the next one peeks in at the bottom
}

// ---- care ----------------------------------------------------------------------------------

void Game::pet() {
    pet_react_end = clock_ms + PET_REACT_MS;
    petting = 1;
    hint_pet = 0;
    idle_act = IDLE_NONE;
    bool foal = stage() == STAGE_FOAL;     // just above her head, a foal's is lower
    burst(P_HEART, SCREEN_W / 2 + pet_x + facing * (foal ? 28 : 42), foal ? 176 : 112, 3);   // just above her head
    cue(SFX_PET);
    remember();
    did |= DID_PET;
    pet_gain();
    dirty = 1;
}

// Hearts every time, happiness rationed. Saved too, but at most once a minute (flash wear).
void Game::pet_gain() {
    if (pet_cooling && !due(pet_gain_at)) return;
    s.stat[HAPPY] = (u16)clamp(s.stat[HAPPY] + PET_HAPPY);
    pet_gain_at = clock_ms + PET_COOLDOWN_MS;
    pet_cooling = 1;
    if (!pet_saved_at || since(pet_saved_at) >= 60000) { want_save = 1; pet_saved_at = stamp(); }
}

void Game::minute() {
    u16* v = s.stat;
    u16 old[NSTATS];
    for (int i = 0; i < NSTATS; i++) old[i] = v[i];
    if (scene == SC_LEAVE || scene == SC_AWAY || scene == SC_RETURN || (scene == SC_ASK && r_back == SC_AWAY))
        return;                            // out with friends (a question asked on her break too)
    if (scene == SC_SLEEP || scene == SC_LOUNGE) {   // resting: energy refills, other needs slow down
        v[ENERGY] = (u16)clamp(v[ENERGY] + SLEEP_ENERGY_GAIN);
        v[HUNGER] = (u16)clamp(v[HUNGER] - DECAY_HUNGER / 2);
        v[CLEAN] = (u16)clamp(v[CLEAN] - DECAY_CLEAN / 2);
    } else {
        v[HUNGER] = (u16)clamp(v[HUNGER] - DECAY_HUNGER);
        v[HAPPY] = (u16)clamp(v[HAPPY] - DECAY_HAPPY);
        v[ENERGY] = (u16)clamp(v[ENERGY] - DECAY_ENERGY);
        v[CLEAN] = (u16)clamp(v[CLEAN] - DECAY_CLEAN);
    }
    if (!screen_on)                        // left alone she gets peckish, never miserable
        for (int i = 0; i < NSTATS; i++) {
            if (v[i] < DARK_FLOOR && old[i] >= DARK_FLOOR) v[i] = DARK_FLOOR;
            else if (v[i] < old[i] && old[i] < DARK_FLOOR) v[i] = old[i];
        }
    dirty = 1;
}

void Game::eat(int t) {                    // the chosen snack: all three nourish the same
    u16* v = s.stat;
    treat = (u8)t;
    s.last_treat = (u8)(t + 1);            // she remembers it next time you meet
    remember();
    v[HUNGER] = (u16)clamp(v[HUNGER] + FEED_GAIN);
    v[HAPPY] = (u16)clamp(v[HAPPY] + TREAT_HAPPY);
    go(SC_EAT);
    cue(SFX_EAT);
    want_save = 1;
}

// Parent settings: BOOT (or tap) picks a row, PWR (or tap) changes it.
void Game::settings_input(int type, int x, int y) {
    if (set_page == PG_CLOCK) { clock_input(type, x, y); return; }
    if (set_page == PG_BED) { bed_input(type, x, y); return; }
    if (set_page == PG_UPDATE) { update_input(type, x, y); return; }
    if (set_page == PG_ROUTINE || set_page == PG_HABITS) { routine_page_input(type, x, y); return; }
    if (set_page >= PG_HUB) { wifi_input(type, x, y); return; }
    int row = set_row;
    if (type == IN_TOUCH) {
        if ((row = set_touch(y)) < 0) return;
        set_row = (u8)row;
    } else if (type == IN_NEXT) {
        set_row = (u8)((set_row + 1) % SET_ROWS);
        dirty = 1;
        return;
    } else if (type != IN_SELECT) {
        return;
    }
    static const u8 LIMITS[] = {5, 10, 15, 20}, BREAKS[] = {15, 30, 45, 60}, BRIGHT[] = {60, 120, 180, 255};
    static const i8 KEY_OF[SET_ROWS] = {K_VOLUME, K_PLAY_MIN, K_BREAK_MIN, K_LANG, -1, -1, K_BRIGHTNESS, K_CALM,
                                        K_SHAKE, -1, -1};   // what the parent page learns at the next sync
    if (row < SET_ROWS && KEY_OF[row] >= 0) touched(KEY_OF[row]);
    switch (row) {
    case SET_VOLUME: s.volume = (u8)((s.volume + 1) % 3); break;
    case SET_LIMIT: {
        int cur = s.limit_min ? s.limit_min : 10, i = 0;
        while (i < 4 && LIMITS[i] != cur) i++;
        s.limit_min = LIMITS[(i + 1) % 4];
        break;
    }
    case SET_BREAK: {
        int cur = s.break_min ? s.break_min : 30, i = 0;
        while (i < 4 && BREAKS[i] != cur) i++;
        s.break_min = BREAKS[(i + 1) % 4];
        break;
    }
    case SET_BRIGHT: {
        int cur = brightness(), i = 0;
        while (i < 4 && BRIGHT[i] != cur) i++;
        s.bright = BRIGHT[(i + 1) % 4];
        break;
    }
    case SET_CALM:  s.opts ^= OPT_CALM; break;
    case SET_SHAKE: s.opts ^= OPT_NO_SHAKE; break;
    case SET_CLOCK: set_page = PG_HUB; set_row = 0; cue(SFX_TAP); dirty = 1; return;   // the clock & WiFi hub
    case SET_SLEEP: set_page = PG_BED; set_row = 0; cue(SFX_TAP); dirty = 1; return;
    case SET_ROUTINE: set_page = PG_ROUTINE; set_row = 0; cue(SFX_TAP); dirty = 1; return;
    case SET_LANG:  s.lang = (u8)((s.lang + 1) % LANG_COUNT); break;   // every tap: the next language
    case SET_EXIT:
        leave_settings();
        break;
    }
    want_save = 1;
    dirty = 1;
    cue(SFX_TAP);
}

int Game::set_rows() const {
    switch (set_page) {
    case PG_MAIN:  return SET_ROWS;
    case PG_CLOCK: return CLK_ROWS;
    case PG_BED:   return BEDR_ROWS;
    case PG_ROUTINE: return RT_ROWS;
    case PG_HUB:   return HUB_ROWS;
    case PG_WIFI:  return WF_ROWS;
    case PG_WLIST: return wifi_count + 1;
    default:       return 0;
    }
}

int Game::set_touch(int y) {
    int n = set_rows(), slot = (y - SET_Y0) / SET_ROW_H;
    if (y < SET_Y0 || slot >= SET_SLOTS) return -1;
    int r = set_slot_row(n, set_half(n, set_row), slot);
    if (r == SLOT_MORE || r == SLOT_UP) {  // the other half of a long list
        set_row = (u8)(r == SLOT_MORE ? SET_SPLIT : 0);
        dirty = 1;
        cue(SFX_TAP);
    }
    return r < 0 ? -1 : r;
}

static bool leap(int y) { return y % 4 == 0 && (y % 100 || y % 400 == 0); }
static int month_days(int y, int m) {
    static const u8 D[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return D[m - 1] + (m == 2 && leap(y));
}
static u32 day_number(int y, int m, int d) {   // local days since 2000-01-01
    static const u16 CUM[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    u32 n = 0;
    for (int k = 2000; k < y; k++) n += leap(k) ? 366 : 365;
    return n + CUM[m - 1] + (m > 2 && leap(y)) + d - 1;
}

// ---- the calendar's days: Turkish national and religious holidays, Swedish days, New Year -----

static int wday_of(u32 day) { return (int)((day + 5) % 7); }   // 0 = Monday (2000-01-01 was a Saturday)

static u32 easter(int y) {                 // Western Easter Sunday (Anonymous Gregorian algorithm)
    int a = y % 19, b = y / 100, c = y % 100, d = b / 4, e = b % 4, f = (b + 8) / 25, g = (b - f + 1) / 3;
    int h = (19 * a + b - d - g + 15) % 30, i = c / 4, k = c % 4, l = (32 + 2 * e + 2 * i - h - k) % 7;
    int m = (a + 11 * h + 22 * l) / 451, month = (h + l - 7 * m + 114) / 31, day = (h + l - 7 * m + 114) % 31 + 1;
    return day_number(y, month, day);
}

// Ramazan and Kurban Bayrami move with the moon: Diyanet's dates (first day, days). Add a year as it is announced.
static const struct { u16 y; u8 m, d, n; } BAYRAM[] = {{2026, 3, 20, 3}, {2026, 5, 27, 4}, {2027, 3, 9, 3}, {2027, 5, 16, 4}};

int Game::song() const {                   // the first day of a bayram, Midsommarafton
    Cal c = today();
    if (!c.known || kid_birthday()) return SFX_NONE;   // the child's birthday has its own song
    u32 jun19 = day_number(c.year, 6, 19);
    if (c.day == jun19 + (4 - wday_of(jun19) + 7) % 7) return SFX_SONG_MIDSUMMER;
    for (auto& b : BAYRAM) if (b.y == c.year && c.day == day_number(b.y, b.m, b.d)) return SFX_SONG_BAYRAM;
    return SFX_NONE;
}

int Game::fest() const {
    Cal c = today();
    if (!c.known) return 0;
    int md = c.month * 100 + c.mday, f = 0;
    u32 day = c.day;
    if (md >= 1220 || md <= 106) f |= FEST_TREE;                          // the New Year tree (Swedes: till Epiphany)
    if ((md == 1231 && c.minute >= 18 * 60) || (md == 101 && c.minute < 120)) f |= FEST_FIREWORKS;
    u32 nov27 = day_number(c.year, 11, 27), advent = nov27 + (6 - wday_of(nov27) + 7) % 7;   // first Advent Sunday
    if (day >= advent && day <= day_number(c.year, 12, 24)) f |= FEST_ADVENT;
    if (md == 1213) f |= FEST_LUCIA;
    if (md == 423 || md == 519 || md == 830 || md == 1029) f |= FEST_TR;   // Turkey's national days
    if (md == 423) f |= FEST_CHILDREN;                                     // ... the children's one has balloons
    u32 jun19 = day_number(c.year, 6, 19), eve = jun19 + (4 - wday_of(jun19) + 7) % 7;   // Midsommarafton: a Friday
    if (day >= eve && day <= eve + 2) f |= FEST_MIDSUMMER | FEST_SE;
    if (md == 606) f |= FEST_SE;                                           // Sweden's national day
    u32 e = easter(c.year);
    if (day + 3 >= e && day <= e + 1) f |= FEST_EASTER;                    // Maundy Thursday .. Easter Monday
    if (md == 430 && c.minute >= 17 * 60) f |= FEST_VALBORG;               // Walpurgis: the evening bonfire
    for (auto& b : BAYRAM)
        if (b.y == c.year && day >= day_number(b.y, b.m, b.d) && day < day_number(b.y, b.m, b.d) + b.n) f |= FEST_BAYRAM;
    return f;
}

int Game::season() const {
    Cal c = today();
    if (!c.known) return SEASON_NONE;
    return c.month == 12 || c.month <= 2 ? SEASON_WINTER : c.month <= 5 ? SEASON_SPRING : c.month <= 8 ? SEASON_SUMMER
         : SEASON_AUTUMN;
}

void Game::open_clock() {                  // start from what the clock says (or a plain guess)
    Cal c = calendar(wall_s ? wall_s : day_number(2026, 1, 1) * 86400u + 12 * 3600u);
    ed_year = c.year < 2024 ? 2024 : c.year > 2099 ? 2099 : c.year;
    ed_month = c.month; ed_day = c.mday; ed_hour = (u8)(c.minute / 60); ed_min = (u8)(c.minute % 60);
    Cal b = s.hatch_day ? calendar(s.hatch_day * 86400u) : c;
    ed_bmonth = b.month; ed_bday = b.mday;
    set_page = 1;
    set_row = 0;
    dirty = 1;
}

void Game::bed_input(int type, int x, int y) {   // bedtime page: changes apply at once
    int row = set_row, step = 1;
    if (type == IN_TOUCH) {
        if ((row = set_touch(y)) < 0) return;
        set_row = (u8)row;
        step = x < SCREEN_W / 2 ? -1 : 1;
    } else if (type == IN_NEXT) {
        set_row = (u8)((set_row + 1) % BEDR_ROWS);
        dirty = 1;
        return;
    } else if (type != IN_SELECT) {
        return;
    }
    switch (row) {
    case BEDR_ON:   s.opts ^= OPT_NO_BEDTIME; touched(K_BED_ON); break;
    case BEDR_BED:  set_clock_min(T_BED, (clock_min(T_BED) + 1440 + step * 10) % 1440); touched(K_BEDTIME); break;
    case BEDR_WAKE: set_clock_min(T_WAKE, (clock_min(T_WAKE) + 1440 + step * 10) % 1440); touched(K_WAKE_WEEKDAY); break;
    case BEDR_WAKE_WE: set_clock_min(T_WAKE_WE, (clock_min(T_WAKE_WE) + 1440 + step * 10) % 1440); touched(K_WAKE_WEEKEND); break;
    case BEDR_LAMP: {                      // 10 -> 20 -> 30 min -> off -> 10 (left half: the other way)
        static const u8 NEXT[4] = {2, 0, 3, LAMP_OFF}, PREV[4] = {LAMP_OFF, 3, 0, 2};
        s.lamp = (step < 0 ? PREV : NEXT)[s.lamp & 3];
        touched(K_LAMP);
        break;
    }
    case BEDR_BACK: set_page = 0; set_row = SET_SLEEP; break;
    }
    want_save = 1;
    dirty = 1;
    cue(SFX_TAP);
}

void Game::clock_input(int type, int x, int y) {
    int row = set_row, step = 1;
    if (type == IN_TOUCH) {
        if ((row = set_touch(y)) < 0) return;
        set_row = (u8)row;
        step = x < SCREEN_W / 2 ? -1 : 1;
    } else if (type == IN_NEXT) {
        set_row = (u8)((set_row + 1) % CLK_ROWS);
        dirty = 1;
        return;
    } else if (type != IN_SELECT) {
        return;
    }
    // each field wraps around, so the far end is never more than half the range away
    auto spin = [&](int v, int lo, int hi) { return v + step > hi ? lo : v + step < lo ? hi : v + step; };
    switch (row) {
    case CLK_YEAR:   ed_year = (u16)spin(ed_year, 2024, 2099); break;
    case CLK_MONTH:  ed_month = (u8)spin(ed_month, 1, 12); break;
    case CLK_DAY:    ed_day = (u8)spin(ed_day, 1, month_days(ed_year, ed_month)); break;
    case CLK_HOUR:   ed_hour = (u8)spin(ed_hour, 0, 23); break;
    case CLK_MIN:    ed_min = (u8)spin(ed_min, 0, 59); break;
    case CLK_BMONTH: if (s.hatched) ed_bmonth = (u8)spin(ed_bmonth, 1, 12); break;
    case CLK_BDAY:   if (s.hatched) ed_bday = (u8)spin(ed_bday, 1, month_days(2000, ed_bmonth)); break;
    case CLK_SAVE:   save_clock(); break;
    case CLK_BACK:   set_page = PG_HUB; set_row = HUB_CLOCK; break;
    }
    if (ed_day > month_days(ed_year, ed_month)) ed_day = (u8)month_days(ed_year, ed_month);
    if (ed_bday > month_days(2000, ed_bmonth)) ed_bday = (u8)month_days(2000, ed_bmonth);
    dirty = 1;
    cue(SFX_TAP);
}

// Her birthday, from the clock page or the parent page: no late party for one already past this year.
void Game::set_hatch_day(u32 day) {
    s.hatch_day = (u16)day;
    s.life_flags &= (u8)~LIFE_ADOPTED;
    Cal c = today(), h = calendar(day * 86400u);
    if (!c.known) return;
    int hd = h.mday > month_days(c.year, h.month) ? month_days(c.year, h.month) : h.mday;
    int last = day_number(c.year, h.month, hd) < c.day ? c.year : c.year - 1;   // the last birthday before today
    if (h.year == c.year) last = c.year;   // born this year: the first party is next year
    if (last - 2000 > s.party_year) s.party_year = (u8)(last - 2000);
}

// Set the clock (seconds = 0) and, once she has hatched, her birthday. The platform writes the
// RTC on F_CLOCK. A birthday set to today still gets its party today; one already past this year
// does not throw a late party.
void Game::save_clock() {
    u32 today_n = day_number(ed_year, ed_month, ed_day);
    wall_s = today_n * 86400u + ed_hour * 3600u + ed_min * 60u;
    cal_ok = 1;
    want_clock = 1;
    s.seen_day = (u16)today_n;             // a big jump in the date is not a long absence
    if (s.hatched) {
        Cal h = s.hatch_day ? calendar(s.hatch_day * 86400u) : Cal{0, 0, 0, 0, 0, 0, 0};
        int y = h.known ? h.year : ed_year;
        auto on = [&](int yr) { int d = ed_bday > month_days(yr, ed_bmonth) ? month_days(yr, ed_bmonth) : ed_bday;
                                return day_number(yr, ed_bmonth, d); };
        bool feb29 = ed_bmonth == 2 && ed_bday == 29;
        auto fits = [&](int yr) { return !feb29 || leap(yr); };   // a 29 February birthday needs a leap year
        while (!fits(y) || on(y) > today_n) y--;   // she cannot be born in the future
        if (on(y) != s.hatch_day) touched(K_HATCH_DAY);
        set_hatch_day(on(y));
    }
    want_save = 1;
    set_page = PG_HUB;
    set_row = HUB_CLOCK;
}

// ---- WiFi setup screens (the platform does the radio work and reports back) -----------------

static void copy_name(char* dst, const char* src, int n) {
    int i = 0;
    for (; src && src[i] && i < n - 1; i++) dst[i] = src[i];
    dst[i] = 0;
}

void Game::wifi_request(int req, int arg) {
    wifi_req = (u8)req;
    wifi_arg = (u8)arg;
    if (req == WREQ_START) { wifi_stage = WST_STARTING; qr_side = 0; wifi_net[0] = 0; }
    if (req == WREQ_STOP) { wifi_stage = WST_OFF; qr_side = 0; }
    dirty = 1;
}

// The toy's own network is up: "WIFI:T:WPA;S:<name>;P:<password>;;" as a QR code a phone camera
// joins in one go. Special characters are escaped (the platform avoids them anyway).
void Game::wifi_session(const char* ap, const char* pass) {
    copy_name(wifi_ap, ap, sizeof wifi_ap);
    copy_name(wifi_pass, pass, sizeof wifi_pass);
    char t[128];
    int k = 0;
    auto put = [&](const char* s, bool esc) {
        for (; *s && k < (int)sizeof t - 3; s++) {
            if (esc && (*s == ';' || *s == ',' || *s == ':' || *s == '\\' || *s == '"')) t[k++] = '\\';
            t[k++] = *s;
        }
    };
    put("WIFI:T:WPA;S:", false); put(wifi_ap, true); put(";P:", false); put(wifi_pass, true); put(";;", false);
    t[k] = 0;
    qr_side = (u8)qr_encode(t, qr, QR_MAX_SIDE_);
    wifi_stage = WST_WAIT;
    dirty = 1;
}

void Game::wifi_status(int stage, const char* network) {
    wifi_stage = (u8)stage;
    if (network) copy_name(wifi_net, network, sizeof wifi_net);
    if (stage == WST_OFF) {                // the radio went off by itself: leave its screens
        qr_side = 0;
        if (scene == SC_SETTINGS && (set_page == PG_WSESSION || set_page == PG_WHELP)) { set_page = PG_WIFI; set_row = WF_ADD; }
    }
    dirty = 1;
}

void Game::wifi_list_add(const char* name, bool built_in) {
    if (wifi_count >= WIFI_LIST_MAX) return;
    if (built_in) wifi_fixed |= (u16)(1 << wifi_count);
    copy_name(wifi_names[wifi_count++], name, WIFI_NAME);
    dirty = 1;
}

// Two big buttons along the bottom (left 0, right 1) on the WiFi pages.
static int wifi_button(int x, int y) {
    if (y < WBTN_Y0 || y > WBTN_Y1) return -1;
    return x < SCREEN_W / 2 ? 0 : 1;
}

void Game::wifi_input(int type, int x, int y) {
    int row = set_row, rows = set_rows();
    int btn = -1;
    if (rows) {                            // list pages: BOOT moves, PWR or a tap picks
        if (type == IN_NEXT) { set_row = (u8)((set_row + 1) % rows); dirty = 1; return; }
        if (type == IN_TOUCH) {
            if ((row = set_touch(y)) < 0) return;
            set_row = (u8)row;
        } else if (type != IN_SELECT) return;
    } else {                               // button pages: BOOT switches, PWR or a tap presses
        if (type == IN_NEXT) { wifi_sel ^= 1; dirty = 1; return; }
        if (type == IN_TOUCH) btn = wifi_button(x, y); else if (type == IN_SELECT) btn = wifi_sel;
        if (btn < 0) return;
    }
    bool result = wifi_stage >= WST_OK, under_way = wifi_stage >= WST_JOIN && !result;
    switch (set_page) {
    case PG_HUB:
        if (row == HUB_CLOCK) { open_clock(); break; }
        if (row == HUB_WIFI) { set_page = PG_WIFI; set_row = 0; break; }
        if (row == HUB_UPDATE) {           // a stale result is not shown again; a known newer version is
            if (!update_busy()) update_stage = UST_IDLE;
            set_page = PG_UPDATE; wifi_sel = 1;
            break;
        }
        set_page = PG_MAIN; set_row = SET_CLOCK;
        break;
    case PG_WIFI:
        if (row == WF_ADD) { set_page = wifi_busy() ? PG_WSESSION : PG_WSTART; wifi_sel = 1; break; }
        if (row == WF_LIST) { set_page = PG_WLIST; set_row = 0; break; }
        set_page = PG_HUB; set_row = HUB_WIFI;
        break;
    case PG_WSTART:                        // GERİ | BAŞLAT
        if (btn == 1) { wifi_request(WREQ_START); set_page = PG_WSESSION; wifi_sel = 1; }
        else { set_page = PG_WIFI; set_row = WF_ADD; }
        break;
    case PG_WSESSION:
        if (result) {                      // TAMAM / BİTİR | TEKRAR
            bool ok = wifi_stage == WST_OK || wifi_stage == WST_OK_NOCLOCK || wifi_stage == WST_FULL;
            if (btn == 1 && !ok) { wifi_request(wifi_stage == WST_TIMEOUT ? WREQ_START : WREQ_RETRY); break; }
            if (btn == 1 || btn == 0) { wifi_request(WREQ_STOP); set_page = PG_WIFI; set_row = WF_LIST; }
            break;
        }
        if (btn == 0 && !under_way) { set_page = PG_WHELP; break; }   // YARDIM
        if (btn == 1) leave_settings();    // OYUNA DÖN: play on, the setup carries on
        break;
    case PG_WHELP:
        set_page = PG_WSESSION;
        break;
    case PG_WLIST:
        if (row >= wifi_count) { set_page = PG_WIFI; set_row = WF_LIST; break; }
        if (wifi_fixed & (1 << row)) { cue(SFX_REFUSE, V_NONE); return; }   // built into the firmware
        set_page = PG_WFORGET; wifi_sel = 0; wifi_arg = (u8)row;
        break;
    case PG_WFORGET:                       // GERİ | UNUT
        if (btn == 1) wifi_request(WREQ_FORGET, wifi_arg);
        set_page = PG_WLIST; set_row = 0;
        break;
    }
    dirty = 1;
    cue(SFX_TAP);
}

// ---- firmware update page (the platform checks, downloads and verifies; see fw/src/ota.cpp) --------

void Game::update_status(int stage, int percent, int version) {
    update_stage = (u8)stage;
    update_pct = (u8)(percent < 0 ? 0 : percent > 100 ? 100 : percent);
    if (version > 0) update_ver = (u16)version;
    dirty = 1;
}

int Game::update_view() const {
    bool rest = update_stage == UST_IDLE || update_stage == UST_LATEST || update_stage == UST_AVAILABLE;
    if (rest && update_waiting()) return UST_AVAILABLE;
    return update_stage == UST_AVAILABLE ? UST_LATEST : update_stage;   // AVAILABLE needs a newer version
}

// GERİ | the action: KONTROL ET, YÜKLE (only on USB power or >= 50 % battery) or TEKRAR (a new check).
// While it downloads, verifies and restarts there is nothing to press: the page stays until the restart.
void Game::update_input(int type, int x, int y) {
    int v = update_view();
    if (v >= UST_DOWNLOADING && v <= UST_RESTARTING) return;
    bool action = v != UST_CHECKING && (v != UST_AVAILABLE || update_allowed());
    int btn = -1;
    if (type == IN_NEXT) { if (action) wifi_sel ^= 1; dirty = 1; return; }
    if (type == IN_TOUCH) btn = wifi_button(x, y); else if (type == IN_SELECT) btn = action ? wifi_sel : 0;
    if (btn < 0) return;
    if (btn == 1 && !action) { if (v == UST_AVAILABLE) cue(SFX_REFUSE, V_NONE); return; }   // the battery rule
    if (btn == 0) { set_page = PG_HUB; set_row = HUB_UPDATE; }
    else if (v == UST_AVAILABLE) { update_req = UREQ_INSTALL; update_stage = UST_DOWNLOADING; update_pct = 0; }
    else { update_req = UREQ_CHECK; update_stage = UST_CHECKING; }
    dirty = 1;
    cue(SFX_TAP);
}

// Out of the settings, back to where the grown-up found her: an egg stays an egg, a sleeper sleeps.
void Game::leave_settings() {
    if (!s.hatched) go((s.birth_flags & BIRTH_CHOSEN) ? SC_EGG : SC_EGG_PICK);
    else if (back_scene == SC_SLEEP && back_night && !bedtime() && today().known) {   // morning came meanwhile
        go(plugged && !screen_on ? SC_LOUNGE : SC_HOME);   // closed in the dark: up quietly, as at check_bedtime
        if (screen_on) { if (!routines_on()) cue(SFX_WAKE, V_MORNING); greet(); }   // (the routine says hello)
    } else if (back_scene == SC_SLEEP) {   // the same sleep goes on: no new nap bonus, no new dreams
        go(SC_SLEEP);
        scene_ms = back_ms;
        standing = back_standing;
        night_sleep = back_night || bedtime() != BED_NONE;
    }
    else go(plugged && !screen_on ? SC_LOUNGE : SC_HOME);   // closed in the dark on the charger: the lounger
}

void Game::choose_egg() {                  // this one is mine: her colours are set for life
    s.character = sel;
    s.birth_flags |= BIRTH_CHOSEN;
    want_save = 1;
    taps = 0;
    go(SC_EGG);
    cue(SFX_CHOOSE);
}

bool Game::foam_window() const {
    return scene == SC_WASH && scene_ms >= FOAM_FROM_MS && scene_ms < FOAM_TO_MS;
}

void Game::pop_foam(int i) {               // bath: each puff pops once; the first becomes a crown
    if (i < 0 || i > 2 || (foam_mask & (1 << i)) || !foam_window()) return;
    static const short FX[3] = {104, 184, 264}, FY[3] = {190, 150, 190};
    foam_mask |= (u8)(1 << i);
    foam_at[i] = (u16)scene_ms;
    burst(P_RING, FX[i], FY[i], 1);
    burst(P_BUBBLE, FX[i], FY[i], 2);
    cue(SFX_POP);
    for (int k = 1; k <= 3; k++)           // next unpopped puff for the buttons
        if (!(foam_mask & (1 << ((i + k) % 3)))) { foam_sel = (u8)((i + k) % 3); break; }
}

void Game::start_stars() {                 // the star-popping game (needs a bit of energy)
    u16* v = s.stat;
    pet_x = 0;                             // staged centre-front, whichever way she was wandering
    facing = 1;
    if (v[ENERGY] < PLAY_MIN_ENERGY) { go(SC_REFUSE); cue(SFX_REFUSE); return; }
    v[HAPPY] = (u16)clamp(v[HAPPY] + PLAY_HAPPY);
    v[ENERGY] = (u16)clamp(v[ENERGY] - PLAY_COST);
    v[HUNGER] = (u16)clamp(v[HUNGER] - PLAY_HUNGER);
    v[CLEAN] = (u16)clamp(v[CLEAN] - PLAY_DIRT);
    score = 0;
    sel = 0;
    for (int i = 0; i < GAME_TARGETS; i++) spawn_target(i, 250 + i * 70);
    go(SC_GAME);
    cue(SFX_PLAY);
    want_save = 1;
}

// A sum for a child who already knows her numbers: no answer below 0, the two wrong ones near the right one.
void Game::math_new() {
    int max = m_level == 0 ? 5 : m_level == 1 ? 10 : 20;
    m_op = (u8)(random() % 2);
    if (m_op == 0) { m_a = (u8)(random() % max); m_b = (u8)(1 + random() % (max - m_a)); }
    else { m_a = (u8)(2 + random() % (max - 1)); m_b = (u8)(1 + random() % m_a); }
    int ans = m_op ? m_a - m_b : m_a + m_b;
    m_ok = (u8)(random() % 3);
    static const signed char NEAR[6] = {1, -1, 2, -2, 3, -3};
    int wrong[2], n = 0;                   // two near misses, never below 0, never the same twice
    for (int k = (int)(random() % 6), j = 0; n < 2 && j < 6; j++) {
        int v = ans + NEAR[(k + j) % 6];
        if (v >= 0 && (n == 0 || v != wrong[0])) wrong[n++] = v;
    }
    for (int i = 0, w = 0; i < 3; i++) m_ans[i] = (u8)(i == m_ok ? ans : wrong[w++]);
    m_tries = 0; m_bad = 0xFF;
    m_right_at = m_wrong_at = 0;
    sel = 1;
    dirty = 1;
}

// The news of a newly earned accessory: on the home screen while someone looks, for ACC_NEW_MS.
void Game::acc_news() {
    Cal c = today();                       // the first time she is seen at home on a morning: today's weather
    if (scene == SC_HOME && screen_on && !acc_new && c.known && c.minute < 12 * 60 && wx_day != c.day && weather()) {
        wx_day = c.day;
        wx_card_at = clock_ms ? clock_ms : 1;
        dirty = 1;
    }
    int song = scene == SC_HOME && screen_on && c.known && s.song_day != c.day && !bedtime() && !greeting && !party
               ? this->song() : SFX_NONE;   // the holiday's song: once, the first time she is seen at home that day
    if (song) { s.song_day = c.day; want_save = 1; cue(song); burst(P_NOTE, SCREEN_W / 2 + pet_x, 170, 6); dirty = 1; }
    if (!acc_new || scene != SC_HOME || !screen_on) return;
    if (!acc_new_at) { acc_new_at = clock_ms ? clock_ms : 1; burst(P_SPARKLE, 90, 150, 6); cue(SFX_CHEER); dirty = 1; }
    else if (clock_ms - acc_new_at >= ACC_NEW_MS) { acc_new = 0; acc_new_at = 0; dirty = 1; }
}

void Game::add_star() {
    if (s.stars == 0xFFFF) return;
    s.stars++;
    for (int a = 0; a < ACC_COUNT; a++)
        if (ACC_STARS[a] && s.stars == ACC_STARS[a]) { acc_new = (u8)a; acc_new_at = 0; }   // shown at home next
    want_save = 1;
}

void Game::math_answer(int i) {
    if (m_right_at || m_done_at || i < 0 || i > 2) return;   // the right answer is on show: wait for the next
    if (i == m_ok) {
        if (!m_tries) m_right++;
        m_right_at = clock_ms ? clock_ms : 1;
        burst(P_CONFETTI, 68 + i * 116, 330, 6);
        if (scene == SC_LETTER) say_clip(m_a);   // the letter and its word again, the word on show
        else cue(SFX_CHEER);
    } else {
        m_tries++;
        m_bad = (u8)i;
        m_wrong_at = clock_ms ? clock_ms : 1;
        if (scene == SC_LETTER) say_clip(m_a);   // hear it again
        else cue(SFX_TAP);                 // gently: try another
    }
    dirty = 1;
}

void Game::pairs_new() {
    static const u8 N[3] = {6, 8, 12};
    p_n = N[p_level];
    for (int i = 0; i < p_n; i++) p_face[i] = (u8)(i / 2);
    for (int i = p_n - 1; i > 0; i--) {    // shuffle
        int j = (int)(crandom() % (u32)(i + 1));
        u8 f = p_face[i]; p_face[i] = p_face[j]; p_face[j] = f;
    }
    p_up = p_got = 0;
    p_first = p_second = 0xFF;
    p_miss = 0;
    p_peek_at = p_done_at = 0;
    sel = 0;
    dirty = 1;
}

void Game::pairs_flip(int i) {
    if (i < 0 || i >= p_n || p_done_at || p_peek_at || (p_up >> i & 1)) return;   // (a wrong pair is showing)
    p_up |= (u16)(1u << i);
    dirty = 1;
    if (p_first == 0xFF) { p_first = (u8)i; cue(SFX_TAP); return; }
    p_second = (u8)i;
    if (p_face[p_first] != p_face[i]) { p_miss++; p_peek_at = clock_ms ? clock_ms : 1; cue(SFX_TAP); return; }
    p_got |= (u16)(1u << p_first | 1u << i);
    p_first = p_second = 0xFF;
    int x0, y0, x1, y1;
    pair_rect(p_n, i, &x0, &y0, &x1, &y1);
    burst(P_STAR, (x0 + x1) / 2, (y0 + y1) / 2, 5);
    if (p_got != (u16)((1u << p_n) - 1)) { cue(SFX_DRESS); return; }
    p_done_at = clock_ms ? clock_ms : 1;   // all found: a cheer, a star, bigger or smaller next time
    s.stat[HAPPY] = (u16)clamp(s.stat[HAPPY] + TREAT_HAPPY);
    add_star();
    int pairs = p_n / 2;
    if (p_miss <= pairs && p_level < 2) p_level++;
    else if (p_miss > pairs * 2 && p_level > 0) p_level--;
    burst(P_CONFETTI, SCREEN_W / 2, 200, 10);
    cue(SFX_CHEER);
    want_save = 1;
}

void Game::say_clip(int i) {
    cue(SFX_SAY, V_NONE);
    lclip = (u16)(i + 1);
}

// The letter game: a letter to hear, three tiles. The letters come in the order Turkish first grade teaches
// them (E L A K İ N O M U T ...): the first 10 at first, 19, then all 28; at the top level the third tile may be
// its look-alike (S/Ş, O/Ö, B/D ...), before that never.
static const u8 LETTER_ORDER[LETTER_COUNT] = {5, 13, 0, 12, 10, 15, 16, 14, 23, 22, 24, 26, 17, 19, 9, 4, 20, 1,
                                              27, 3, 7, 21, 2, 18, 8, 25, 6, 11};
static const signed char LETTER_TWIN[LETTER_COUNT] = {   // A B C Ç D E F G H I İ J K L M N O Ö P R S Ş T U Ü V Y Z
    -1, 4, 3, 2, 1, -1, -1, -1, -1, 10, 9, -1, -1, -1, 15, 14, 17, 16, 1, -1, 21, 20, -1, 24, 23, -1, -1, -1};

void Game::letter_new() {
    int pool = l_level == 0 ? 10 : l_level == 1 ? 19 : LETTER_COUNT, t;
    do t = LETTER_ORDER[random() % (u32)pool]; while (t == m_a);   // never the same letter twice running
    int tiles[3] = {t, -1, -1}, n = 1;
    if (l_level == 2 && LETTER_TWIN[t] >= 0) tiles[n++] = LETTER_TWIN[t];
    while (n < 3) {
        int c = LETTER_ORDER[random() % (u32)pool];
        if (c != tiles[0] && c != tiles[1] && (l_level == 2 || c != LETTER_TWIN[t])) tiles[n++] = c;
    }
    m_ok = (u8)(random() % 3);
    for (int i = 0, k = 1; i < 3; i++) m_ans[i] = (u8)(i == m_ok ? t : tiles[k++]);
    m_a = (u8)t;
    m_tries = 0; m_bad = 0xFF;
    m_right_at = m_wrong_at = 0;
    sel = 1;
    dirty = 1;
    say_clip(t);
}

// The spelling game: she says a word, the child puts it together letter by letter from w_k tiles under its
// boxes. w_level picks the length: up to 5 letters, up to 6, then any (the list's own shortest words first).
int Game::spell_len() const {
    int n = 0;
    while (n < SPELL_MAX && SPELL_LETTERS[w_word][n] != 0xFF) n++;
    return n;
}

void Game::spell_new() {
    int lo = SPELL_FROM[w_level == 0 ? 0 : w_level == 1 ? 6 : 7], hi = SPELL_FROM[w_level == 0 ? 6 : w_level == 1 ? 7 : SPELL_MAX + 1];
    if (hi <= lo) { lo = 0; hi = SPELL_COUNT; }   // (no words that long: any)
    u16 prev = w_word;
    do w_word = (u16)(lo + random() % (u32)(hi - lo)); while (w_word == prev && hi - lo > 1);
    w_got = w_miss = 0;
    w_word_at = w_wrong_at = 0;
    w_bad = 0xFF;
    spell_tiles();
    say_clip(LETTER_COUNT + w_word);
}

void Game::spell_tiles() {
    int want = SPELL_LETTERS[w_word][w_got], ok = (int)(random() % w_k);
    for (int i = 0; i < w_k; i++) {
        int c = want;
        if (i != ok)                       // another letter, not on another tile yet
            for (bool dup = true; dup;) {
                c = (int)(random() % ALPHA_COUNT);
                dup = c == want;
                for (int j = 0; j < i; j++) dup |= c == w_ch[j];
            }
        w_ch[i] = (u8)c;
    }
    sel = 0;
    dirty = 1;
}

void Game::spell_pick(int i) {
    if (w_word_at || w_done_at || i < 0 || i >= w_k) return;   // a finished word is on show
    if (w_ch[i] != SPELL_LETTERS[w_word][w_got]) {   // not that one: it shakes, and she says the word again
        w_miss++;
        w_bad = (u8)i;
        w_wrong_at = clock_ms ? clock_ms : 1;
        say_clip(LETTER_COUNT + w_word);
        dirty = 1;
        return;
    }
    w_bad = 0xFF;
    int n = spell_len();
    burst(P_SPARKLE, spell_box_x(n, w_got), SPELL_BOX_Y, 3);
    if (++w_got < n) { cue(SFX_POP); spell_tiles(); return; }
    if (!w_miss) w_right++;               // the whole word: she says it again, a cheer
    w_word_at = clock_ms ? clock_ms : 1;
    burst(P_CONFETTI, SCREEN_W / 2, 220, 8);
    say_clip(LETTER_COUNT + w_word);
    dirty = 1;
}

// Volleyball: any tap (or PWR) is a hop; one as the ball comes down over her knocks it back.
void Game::volley_tap() {
    if (v_done_at || (v_hop_at && clock_ms - v_hop_at < VOLLEY_HOP)) return;   // mid-hop: a hammered screen waits
    v_hop_at = clock_ms ? clock_ms : 1;
    dirty = 1;
    if (v_stage != VS_IN || v_t + VOLLEY_EARLY < v_fly || v_t > (u32)v_fly + VOLLEY_LATE) return;   // a hop at nothing
    v_hits++;
    v_streak++;
    v_got |= (u8)(1u << (v_n - 1));
    v_from = (u16)v_t;
    v_stage = VS_OUT;
    v_t = 0;
    burst(P_SPARKLE, VOLLEY_HX, VOLLEY_HY, 3);
    cue(SFX_NOTE1 + (v_hits - 1) % 3);
}

// the ball is done with (back over the net, or rolled away): the friend sends the next, or the round is over
void Game::volley_next(bool back) {
    v_t = 0;
    if (v_n >= VOLLEY_BALLS) {             // the round: a cheer, happier, a star for a good one
        v_done_at = clock_ms ? clock_ms : 1;
        s.stat[HAPPY] = (u16)clamp(s.stat[HAPPY] + TREAT_HAPPY);
        if (v_hits >= VOLLEY_STAR) add_star();
        burst(P_CONFETTI, SCREEN_W / 2, 200, 10);
        cue(SFX_CHEER);
        want_save = 1;
        return;
    }
    v_n++;
    v_stage = back ? VS_IN : VS_READY;     // knocked back: she returns it at once; a miss: she picks it up first
    int f = VOLLEY_FLY - (v_streak >= 2 ? (v_streak - 1) * VOLLEY_FASTER : 0);
    v_fly = (u16)(f < VOLLEY_FAST ? VOLLEY_FAST : f);
}

void Game::open_toy(int toy) {             // Oyna's toy box
    switch (toy) {
    case TOY_LETTER:
        m_n = m_right = 0;
        m_done_at = 0;
        m_a = 0xFF;
        if (l_level > 2) l_level = 0;
        letter_new();
        go(SC_LETTER);
        return;                            // (no tap: the first thing heard is what she says)
    case TOY_SPELL:
        w_n = w_right = 0;
        w_done_at = 0;
        if (w_level > 2) w_level = 0;
        w_k = w_level ? 4 : 3;
        spell_new();
        go(SC_SPELL);
        return;                            // (no tap: the first thing heard is what she says)
    case TOY_MATH:
        m_n = m_right = 0;
        m_done_at = 0;
        if (m_level > 2) m_level = 1;
        math_new();
        go(SC_MATH);
        break;
    case TOY_PAIRS:
        p_level = p_level > 2 ? 0 : p_level;
        pairs_new();
        go(SC_PAIRS);
        break;
    case TOY_LOVE:                         // not a game: hearts, and one more for the parents to see
        if (s.love < 0xFFFF) s.love++;     // (saved with the next save, not a flash write per press)
        burst(P_HEART, 242, 264, 8);
        cue(SFX_PET);
        dirty = 1;
        return;
    case TOY_PAGE:
        toy_page ^= 1;
        sel = TOY_PAGE;
        dirty = 1;
        break;
    case TOY_STARS: start_stars(); return;
    case TOY_MUSIC:
        note_count = 0; echo_i = 0; sel = 1;
        for (int i = 0; i < 3; i++) flower_at[i] = 0xFFFF;
        go(SC_MUSIC);
        break;
    case TOY_CLOUD: {
        static const short LANES[3] = {64, 184, 304};
        cloud_x = walk_to = SCREEN_W / 2;  // walk_to doubles as the steered target here
        tilt = tilt_f = 0;
        tilt_at = 0;
        landed = 0;
        for (int i = 0; i < FEATHERS; i++) {
            fea[i].x = LANES[(i * 2 + (int)(crandom() % 2)) % 3];
            fea[i].y = 120;
            fea[i].state = 0;
        }
        go(SC_CLOUD);
        break;
    }
    case TOY_MARBLE:                       // roll the ball into the glowing hole
        cloud_x = SCREEN_W / 2;
        roll_x = (i16)(cloud_x * 16);
        walk_to = 0;                       // 0: nobody steers by touch (yet)
        roll_v = lean = cloud_vx = 0;
        tilt = tilt_f = 0;
        tilt_at = 0;
        landed = hole_rest = 0;
        hole_x = (i16)(crandom() % 2 ? 64 : 304);
        go(SC_MARBLE);
        break;
    case TOY_BALLOON: {                    // fly the balloon through the star rings
        static const short LANES[3] = {64, 184, 304};
        cloud_x = SCREEN_W / 2;
        walk_to = 0;                       // (as the ball: nobody steers by touch yet)
        cloud_vx = 0;
        tilt = tilt_f = 0;
        tilt_at = 0;
        landed = 0;
        for (int i = 0; i < FEATHERS; i++) {   // (the rings live where the cloud's feathers do)
            fea[i].x = LANES[(i * 2 + (int)(crandom() % 2)) % 3];
            fea[i].y = 104;
            fea[i].state = 0;
        }
        go(SC_BALLOON);
        break;
    }
    case TOY_VOLLEY:                       // a friend serves after a moment
        v_stage = VS_READY;
        v_n = 1;
        v_hits = v_streak = v_got = 0;
        v_fly = VOLLEY_FLY;
        v_from = 0;
        v_t = v_hop_at = v_done_at = 0;
        go(SC_VOLLEY);
        break;
    case TOY_DRESS:
        preview = s.accessory;
        dress_page = (u8)(s.accessory ? (s.accessory - 1) / DRESS_PER_PAGE : 0);
        acc_locked_at = 0;
        go(SC_DRESS);
        break;
    default: go(SC_HOME); return;
    }
    cue(SFX_TAP);
}

void Game::play_note(int f) {              // a flower sings; she will sing the tune back
    if (f < 0 || f > 2) return;
    flower_at[f] = (u16)(scene_ms > 60000 ? 60000 : scene_ms);
    if (note_count == NOTES) {
        for (int i = 1; i < NOTES; i++) notes[i - 1] = notes[i];
        note_count--;
    }
    notes[note_count++] = (u8)f;
    last_note_ms = scene_ms;
    echo_i = 0;                            // a new note cancels a pending echo
    cue(SFX_NOTE1 + f);
}

// The cable. A sample only counts once the next one agrees (a wobbly connector), and the first
// sample after power-up just says how things are: no fanfare for booting on the charger.
void Game::set_plugged(bool usb) {
    u8 p = usb ? 1 : 0;
    if (!plug_known) { plug_known = 1; plugged = plug_raw = p; return; }
    bool agree = p == plug_raw;
    plug_raw = p;
    if (!agree || p == plugged) return;
    plugged = p;
    if (!p) unplug_at = stamp();
    // Only at home (or on the lounger) does the cable light the screen and change the scene: not
    // while she sleeps, not out with friends, not an egg, not mid-action or in the settings.
    if (scene != SC_HOME && scene != SC_INFO && scene != SC_LOUNGE) return;
    if (phase() != PH_NIGHT) { screen_on = 1; idle_ms = 0; }   // at night the room stays dark
    dirty = 1;
    if (!p) {
        if (scene == SC_LOUNGE) { go(SC_HOME); cue(SFX_WAKE); burst(P_SPARKLE, SCREEN_W / 2 + pet_x, 200, 4); }
        return;
    }
    if (scene == SC_LOUNGE) return;
    bool quiet = unplug_at && since(unplug_at) < PLUG_QUIET_MS;
    pet_x = 0;
    facing = 1;
    if (phase() == PH_NIGHT && s.stat[ENERGY] < NEED_LOW) { act(MENU_SLEEP); return; }   // tired: to bed
    go(SC_LOUNGE);                         // otherwise: a lie-down on the lounger (sun by day, a mask at night)
    if (!quiet && screen_on) cue(SFX_CHARGE);   // the room stays quiet when the screen does
}

// BOOT, sampled every loop. Taps are counted and turned into IN_NEXT only when the sequence is
// over; three quick presses with the last one held become IN_PARENT instead, with no cursor moves.
void Game::set_boot(bool down) {
    u32 now = clock_ms + acc_ms;
    if (down != (bool)boot_down) {
        if (boot_t && now + 1 - boot_t < KEY_BOUNCE_MS) return;   // contact bounce (unsigned: wrap-safe)
        if (down && boot_taps && now + 1 - boot_t > TAP_GAP_MS) {  // a late press: the old taps first
            int n = boot_taps;
            boot_taps = 0;
            while (n--) input(IN_NEXT, 0, 0);
        }
        boot_down = down;
        if (!down && !boot_fired) boot_taps++;
        boot_fired = 0;
        boot_t = now + 1;
    }
    if (boot_down && !boot_fired && boot_taps >= PARENT_TAPS - 1 && now + 1 - boot_t >= PARENT_HOLD_MS) {
        boot_fired = 1;                    // the grown-up gesture
        boot_taps = 0;
        input(IN_PARENT, 0, 0);
    }
    if (!boot_down && boot_taps && now + 1 - boot_t >= TAP_GAP_MS) {   // just taps: move along
        int n = boot_taps;
        boot_taps = 0;
        while (n--) input(IN_NEXT, 0, 0);
    }
}

void Game::set_tilt(int v) {
    tilt = (i16)(v < -100 ? -100 : v > 100 ? 100 : v);
    tilt_at = clock_ms ? clock_ms : 1;
}

int Game::steer() {                        // light smoothing (it lagged ~400 ms), then a small dead zone
    bool fresh = tilt_at && (u32)(clock_ms - tilt_at) <= TILT_STALE_MS;
    tilt_f = (i16)((tilt_f + (fresh ? tilt : 0)) / 2);
    return tilt_f > TILT_DEAD ? tilt_f - TILT_DEAD : tilt_f < -TILT_DEAD ? tilt_f + TILT_DEAD : 0;
}

void Game::mode_input(int type, int x, int y) {
    if (type == IN_TOUCH && x >= HOUSE_X0 && y <= HOUSE_Y1) { go(SC_HOME); cue(SFX_TAP); return; }   // house
    switch (scene) {
    case SC_TOYS:
        if (type == IN_TOUCH) {
            for (int i = 0; i < TOY_COUNT; i++) {
                int cx, cy;
                toy_at(i, &cx, &cy);
                if (toy_shown(i) && iabs(x - cx) <= 52 && iabs(y - cy) <= 52) { press(i); open_toy(i); return; }
            }
        } else if (type == IN_NEXT) {      // BOOT: the next tile on this page
            do sel = (u8)((sel + 1) % TOY_COUNT); while (!toy_shown(sel));
            dirty = 1;
            cue(SFX_TAP);
        }
        else { press(sel); open_toy(sel); }                         // PWR or shake: the highlighted toy
        break;
    case SC_PAIRS:                         // touch a card; BOOT moves, PWR turns the highlighted one
        if (type == IN_TOUCH) { int i = pair_at(p_n, x, y); if (i >= 0) pairs_flip(i); }
        else if (type == IN_NEXT) { sel = (u8)((sel + 1) % p_n); dirty = 1; cue(SFX_TAP); }
        else if (type == IN_SELECT) pairs_flip(sel);
        break;
    case SC_MATH: case SC_LETTER:          // three answers along the bottom; BOOT moves, PWR picks
        if (type == IN_TOUCH) {
            if (y >= MATH_Y0 && y <= MATH_Y1) math_answer(x * 3 / SCREEN_W);
            else if (scene == SC_LETTER && y >= LETTER_EAR_Y0 && y < LETTER_EAR_Y1 && !m_right_at && !m_done_at) say_clip(m_a);
        }
        else if (type == IN_NEXT) { sel = (u8)((sel + 1) % 3); dirty = 1; cue(SFX_TAP); }
        else if (type == IN_SELECT) math_answer(sel);
        break;
    case SC_SPELL:                         // the tiles along the bottom, the word's boxes above; touch above: again
        if (type == IN_TOUCH) {
            if (y >= MATH_Y0 && y <= MATH_Y1) spell_pick(x * w_k / SCREEN_W);
            else if (y >= LETTER_EAR_Y0 && y < LETTER_EAR_Y1 && !w_word_at && !w_done_at) say_clip(LETTER_COUNT + w_word);
        }
        else if (type == IN_NEXT) { sel = (u8)((sel + 1) % w_k); dirty = 1; cue(SFX_TAP); }
        else if (type == IN_SELECT) spell_pick(sel);
        break;
    case SC_MUSIC:
        if (type == IN_TOUCH) {
            for (int i = 0; i < 3; i++)
                if (iabs(x - (64 + i * 120)) <= 48 && iabs(y - 270) <= 56) { sel = (u8)i; play_note(i); return; }
        } else if (type == IN_NEXT) { sel = (u8)((sel + 1) % 3); dirty = 1; }
        else if (type == IN_SELECT) play_note(sel);
        else if (type == IN_SHAKE) { sel = (u8)((sel + 1) % 3); play_note(sel); }
        break;
    case SC_VOLLEY:                        // (BOOT and a shake do nothing: shaking is not hitting)
        if (type == IN_TOUCH || type == IN_SELECT) volley_tap();
        break;
    case SC_CLOUD: case SC_MARBLE: case SC_BALLOON:
        if (type == IN_TOUCH) walk_to = (i16)(x < 123 ? 64 : x > 245 ? 304 : 184);   // steer by thirds
        else if (type == IN_NEXT) walk_to = (i16)(walk_to >= 304 || walk_to < 64 ? 64 : walk_to + 120);
        else if (type == IN_SELECT) walk_to = SCREEN_W / 2;
        else if (type == IN_SHAKE) burst(P_SPARKLE, cloud_x, scene == SC_MARBLE ? MARBLE_Y - 30 : CLOUD_Y, 3);   // a cosmetic puff
        dirty = 1;
        break;
    case SC_DRESS:
        if (type == IN_TOUCH && look_at(x, y) >= 0) {   // another egg's colours (her name stays her own)
            int i = look_at(x, y);
            u8 l = (u8)(i == s.character ? 0 : i + 1);
            if (s.look != l) want_save = 1;
            s.look = l;
            dress_at = clock_ms ? clock_ms : 1;
            burst(P_SPARKLE, SCREEN_W / 2, 200, 6);
            cue(SFX_DRESS);
        } else if (type == IN_TOUCH) {
            int tile = (x - DRESS_X0) / DRESS_STEP;
            if (y < DRESS_Y0 - 12 || y > DRESS_Y1 + 10 || x < DRESS_X0 || tile >= DRESS_TILES) break;
            int a = dress_tile(tile);
            if (a == -2) { dress_page = (u8)((dress_page + 1) % DRESS_PAGES); dirty = 1; cue(SFX_TAP); }
            else if (a >= 0 && !acc_open(a)) {   // still locked: a little shake, the stars it needs stay shown
                acc_locked = (u8)a;
                acc_locked_at = clock_ms ? clock_ms : 1;
                dirty = 1;
                cue(SFX_TAP);
            } else if (a >= 0) {
                preview = (u8)a;
                if (s.accessory != a) want_save = 1;
                s.accessory = (u8)a;
                dress_at = clock_ms ? clock_ms : 1;
                burst(P_SPARKLE, SCREEN_W / 2 + 40, 140, 3);
                cue(SFX_DRESS);
            }
        } else if (type == IN_NEXT || type == IN_SHAKE) {   // BOOT previews the next one she has
            do preview = (u8)((preview + 1) % ACC_COUNT); while (!acc_open(preview));
            dress_page = (u8)(preview ? (preview - 1) / DRESS_PER_PAGE : dress_page);
            dirty = 1;
        }
        else if (type == IN_SELECT) {
            if (s.accessory != preview) want_save = 1;
            s.accessory = preview;
            dress_at = clock_ms ? clock_ms : 1;
            burst(P_SPARKLE, SCREEN_W / 2 + 40, 140, 3);
            cue(SFX_DRESS);
        }
        break;
    }
}

void Game::act(int item) {
    u16* v = s.stat;
    pet_x = 0;                             // actions are staged centre-front
    facing = 1;
    switch (item) {
    case MENU_FEED:                        // she gets to choose: three big pictures
        sel = treat;
        go(SC_FEED);
        cue(SFX_TAP);
        return;
    case MENU_PLAY:                        // the toy box, from its first page
        sel = 0;
        toy_page = 0;
        go(SC_TOYS);
        cue(SFX_TAP);
        return;
    case MENU_SLEEP:
        sleep_ms = 0;
        napped = 0;
        tucked = 0;
        tuck_ms = 0;
        remember();
        plan_dreams();
        go(SC_SLEEP);
        cue(SFX_SLEEP);
        break;
    case MENU_WASH:
        wash_messes = (u8)messes();        // shown dissolving during the bath
        foam_mask = 0;
        foam_sel = 0;
        v[CLEAN] = MAX_STAT;
        v[HAPPY] = (u16)clamp(v[HAPPY] + TREAT_HAPPY);
        remember();
        celebrated = 0;
        go(SC_WASH);
        cue(SFX_WASH);
        break;
    }
    want_save = 1;
}

// ---- input ---------------------------------------------------------------------------------

void Game::input(int type, int x, int y) {
    if (type == IN_PARENT) {               // a grown-up: call her back early, or open settings
        screen_on = 1;
        idle_ms = 0;
        if (scene == SC_AWAY || scene == SC_LEAVE) { away_ms = 0; come_back(); }
        // (the egg picker too: it is a new toy's first screen, where a grown-up sets language, WiFi and clock)
        else if (scene == SC_HOME || scene == SC_EGG || scene == SC_EGG_PICK || scene == SC_INFO || scene == SC_LOUNGE ||
                 scene == SC_SLEEP) {
            back_scene = scene;
            back_ms = scene_ms;
            back_standing = standing;
            back_night = night_sleep;
            set_row = 0;
            // a WiFi setup or an update under way: straight back to it
            set_page = wifi_busy() ? PG_WSESSION : update_busy() ? PG_UPDATE : PG_MAIN;
            wifi_sel = 1;
            go(SC_SETTINGS);
        }
        return;
    }
    if (type == IN_SHAKE && (s.opts & OPT_NO_SHAKE)) return;
    if (!screen_on) {                      // first touch only wakes the screen
        screen_on = 1;
        idle_ms = 0;
        dirty = 1;
        // deadlines set before a long dark spell would read as "in the future" after ~25 days of
        // dark (u32 wrap): start the cosmetic ones afresh
        pet_cooling = 0;
        wobbling = 0;
        idle_act = IDLE_NONE;
        idle_next = clock_ms + 1000;
        trick_at = 0;
        visitor = 0;
        visit_due = 0;
        if (scene == SC_AWAY) { if (away_ms == 0) come_back(); else away_next(); }   // she's back! (or still out)
        else if (scene == SC_HOME && dark_ms >= REST_RESET_MS) greet();   // after a real break
        return;
    }
    if (scene != SC_AWAY) idle_ms = 0;     // tapping does not keep the away screen lit
    switch (scene) {
    case SC_AWAY:
        if (away_ms == 0) { come_back(); break; }
        burst(P_HEART, SCREEN_W / 2, 170, 2);   // the friends wave back; nothing to win by tapping
        if (type == IN_TOUCH) cue(SFX_POP);     // (not SFX_HELLO: that is her coming-home tune)
        break;
    case SC_SETTINGS:
        settings_input(type, x, y);
        break;
    case SC_ASK:
        routine_input(type, x, y);
        break;
    case SC_TOYS: case SC_MUSIC: case SC_CLOUD: case SC_DRESS: case SC_MARBLE: case SC_BALLOON: case SC_MATH:
    case SC_PAIRS: case SC_LETTER: case SC_SPELL: case SC_VOLLEY:
        mode_input(type, x, y);
        break;
    case SC_WASH:                          // pop the foam puffs (the bath finishes either way)
        if (!foam_window()) break;
        if (type == IN_TOUCH) {
            static const short FX[3] = {104, 184, 264}, FY[3] = {190, 150, 190};
            for (int i = 0; i < 3; i++)
                if (iabs(x - FX[i]) <= 36 && iabs(y - FY[i]) <= 36) { pop_foam(i); break; }
        } else if (type == IN_NEXT) {
            for (int k = 1; k <= 3; k++)
                if (!(foam_mask & (1 << ((foam_sel + k) % 3)))) { foam_sel = (u8)((foam_sel + k) % 3); break; }
            dirty = 1;
        } else {
            pop_foam(foam_sel);
        }
        break;
    case SC_EGG_PICK: {                    // tap an egg to highlight it, tap again (or the heart) to choose
        static const short EX[4] = {100, 268, 100, 268}, EY[4] = {170, 170, 310, 310};
        if (type == IN_TOUCH) {
            if (iabs(x - SCREEN_W / 2) <= 36 && iabs(y - 410) <= 28 && preview) { choose_egg(); break; }
            for (int i = 0; i < 4; i++)
                if (iabs(x - EX[i]) <= 60 && iabs(y - EY[i]) <= 60) {
                    if (preview && sel == i) choose_egg();
                    else { sel = (u8)i; preview = 1; cue(SFX_TAP); dirty = 1; }
                    break;
                }
        } else if (type == IN_SELECT) {
            choose_egg();
        } else {                           // BOOT or shake: highlight the next egg
            sel = (u8)((sel + 1) % 4);
            preview = 1;
            cue(SFX_TAP);
            dirty = 1;
        }
        break;
    }
    case SC_FEED:
        if (type == IN_TOUCH) {
            if (y >= 110 && y <= 300) {    // the three cards
                int t = x / (SCREEN_W / TREAT_COUNT);
                t = t < TREAT_COUNT ? t : TREAT_COUNT - 1;
                press(t);
                eat(t);
            }
        } else if (type == IN_NEXT) {
            sel = (u8)((sel + 1) % TREAT_COUNT);
            dirty = 1;
            cue(SFX_TAP);
        } else if (type == IN_SELECT) {
            press(sel);
            eat(sel);
        }
        break;
    case SC_EGG:                           // taps and shakes both nudge the egg
        if (bedtime() == BED_SLEEP) break; // the egg sleeps through the parent's night too: hatching waits for morning
        dirty = 1;
        wobble_end = clock_ms + WOBBLE_MS;
        wobbling = 1;
        if (++taps >= EGG_TAPS) hatch();
        else cue(SFX_TAP);
        break;
    case SC_LOUNGE:                        // a touch on her: a happy wave; anything else, as at home
        if (type == IN_TOUCH && y >= HEADER_Y1 && y < MENU_Y0) {
            burst(P_HEART, SCREEN_W / 2 + pet_x + facing * 60, 200, 2);
            cue(SFX_PET);
            pet_gain();
            remember();
            break;
        }
        go(SC_HOME);
        [[fallthrough]];
    case SC_HOME:
        if (panel && !photo_open && play_ms >= play_limit_ms()) panel = PANEL_NONE;   // time's up, below
        if (panel) { panel_input(type, x, y); break; }
        if (play_ms >= play_limit_ms()) { if (bedtime()) doze(true); else start_leave(); break; }   // time's up
        if (type == IN_NEXT) {
            menu = (u8)((menu + 1) % MENU_COUNT);
            dirty = 1;
            cue(SFX_TAP);
        } else if (type == IN_SHAKE) {     // shaking the toy = straight to the stars
            menu = MENU_PLAY;
            start_stars();
        } else if (type == IN_SELECT) {
            press(menu);
            act(menu);
        } else if (type == IN_TOUCH) {
            if (y >= MENU_Y0) {            // the whole bottom strip: the nearest button, gutters too
                int item = x / MENU_STEP;
                if (item < 0) item = 0;
                if (item >= MENU_COUNT) item = MENU_COUNT - 1;
                menu = (u8)item;
                press(item);
                act(item);
            } else if (y < HEADER_Y1) {
                go(SC_INFO);
                cue(SFX_INFO);
            } else if (mail_at(x, y) == MAIL_HEARTS) {
                hearts_seen = 1;           // the listener hears it with the next status and forgets them
                heart_rain = hearts_n < HEART_RAIN_MAX ? hearts_n : HEART_RAIN_MAX;
                burst(P_HEART, (MAIL_X0 + MAIL_X1) / 2, MAIL_Y0 + MAIL_H / 2, 8);
                cue(SFX_CHEER);
                dirty = 1;
            } else if (mail_at(x, y) == MAIL_PHOTO) {
                show_panel(PANEL_PHOTOS);
                cue(SFX_TAP);
            } else if (mail_at(x, y) == MAIL_VOICE) {
                show_panel(PANEL_VOICES);
                cue(SFX_TAP);
            } else if (x >= PET_X0 + pet_x && x <= PET_X1 + pet_x && y >= PET_Y0 && y <= PET_Y1) {
                pet();
            }
        }
        break;
    case SC_GAME:
        if (type == IN_TOUCH && x >= HOUSE_X0 && y <= HOUSE_Y1) { go(SC_HOME); cue(SFX_TAP); break; }   // house
        if (type == IN_TOUCH) {
            int best = -1, bestd = 1 << 30;
            for (int i = 0; i < GAME_TARGETS; i++) {   // where the star is drawn right now
                int ty = tgt[i].y + tgt[i].vy * (int)acc_ms / STEP_MS;
                int dx = iabs(x - tgt[i].x), dy = iabs(y - ty);
                if (tgt[i].alive && dx <= TARGET_HIT && dy <= TARGET_HIT && dx + dy < bestd) {
                    best = i;
                    bestd = dx + dy;
                }
            }
            if (best >= 0) pop(best);
            else { burst(P_SPARKLE, x, y, 2); cue(SFX_TAP); }   // a miss still answers
        } else if (type == IN_NEXT) {
            sel = (u8)((sel + 1) % GAME_TARGETS);
            dirty = 1;
            cue(SFX_TAP);
        } else if (type == IN_SELECT) {    // the selected star, or else the highest one in view
            pop(visible(sel) ? sel : highest_visible());
        } else if (type == IN_SHAKE) {     // shake pops the highest star in view
            pop(highest_visible());
        }
        break;
    case SC_ALBUM:                         // look and leaf through the books; the house goes home
        if (type == IN_NEXT || (type == IN_TOUCH && y >= 380 && (x < 38 || x >= SCREEN_W - 38))) {
            int dir = type == IN_TOUCH && x < 38 ? -1 : 1;
            int b = (int)book + dir;
            if (type == IN_NEXT) b = b % books();
            if (b >= 0 && b < books()) { book = (u16)b; cue(SFX_TAP); dirty = 1; }
            break;
        }
        if (type != IN_TOUCH || (x >= HOUSE_X0 && y <= HOUSE_Y1)) { go(SC_HOME); break; }
        if (y >= 82 && y < 82 + 3 * 76 && x >= 12 && x < 12 + 4 * 86) {   // a picture twinkles when touched
            int i = (y - 82) / 76 * 4 + (x - 12) / 86;
            if (i < album()) { burst(P_SPARKLE, 12 + (i % 4) * 86 + 40, 82 + (i / 4) * 76 + 34, 3); cue(SFX_TAP); }
        }
        break;
    case SC_INFO:
        if ((type == IN_TOUCH && x <= BOOK_X1 && y <= BOOK_Y1) || type == IN_SELECT) {   // the album
            album_unseen = 0;
            book = (u16)(books() - 1);     // the newest book
            go(SC_ALBUM);
            cue(SFX_INFO);
            break;
        }
        go(SC_HOME);                       // sound is the parent's setting (volume), not a button here
        break;
    case SC_SLEEP:                         // first the blanket, then waking her up early is allowed
        if (!tucked_in()) {
            tucked = 1;
            tuck_ms = (u16)scene_ms;
            burst(P_HEART, 52, 280, 2);
            cue(SFX_PET);
            dirty = 1;
            break;
        }
        if (bed_locked()) {                // night: a sleepy murmur, and she sleeps on
            burst(P_NOTE, SCREEN_W / 2 + 60, standing ? 170 : 230, 1);
            dirty = 1;
            break;
        }
        wake();
        break;
    case SC_REFUSE:                        // the big pillow: let her sleep right away
        if (type == IN_SELECT || (type == IN_TOUCH && x >= 40 && x <= 328 && y >= 352)) {   // pillow button
            menu = MENU_SLEEP;
            act(MENU_SLEEP);
        } else {
            go(SC_HOME);
        }
        break;
    default:                               // hatching and care animations play out in full
        break;
    }
}

// ---- cosmetic simulation, one STEP_MS at a time ------------------------------------------

void Game::step() {
    bool changed = false;
    if (panel && (scene != SC_HOME || !screen_on || since(panel_at) >= PHOTO_MS)) show_panel(PANEL_NONE);
    if (heart_rain) {                      // the parents' hearts rise over the screen, two at a time
        int k = heart_rain < 2 ? heart_rain : 2;
        burst(P_HEART, 40 + (int)(crandom() % 288), 300 + (int)(crandom() % 60), k);
        heart_rain = (u16)(heart_rain - k);
    }
    for (int i = 0; i < NPART; i++) {
        Part& p = part[i];
        if (p.kind == P_NONE) continue;
        changed = true;
        dirty = 1;                         // (the last one's going too: an open photo is a still picture)
        p.x = (i16)(p.x + p.vx * 2);
        p.y = (i16)(p.y + p.vy * 2);
        if (p.kind == P_CRUMB || p.kind == P_CONFETTI) { if (p.vy < 6) p.vy++; }       // gravity
        if (p.kind == P_BUBBLE) p.x = (i16)(p.x + (((p.life >> 1) & 1) ? 1 : -1));      // wobble
        if (--p.life == 0 || p.y < -24 || p.y > SCREEN_H + 24) p.kind = P_NONE;
    }

    vel_x = 0;
    switch (scene) {
    case SC_EGG:
        if (wobbling) { changed = true; if (due(wobble_end)) wobbling = 0; }
        break;
    case SC_LEAVE:                         // a word first, then off to the right
        facing = 1;
        if (scene_ms > 1200 + FRIEND_MS) { vel_x = 12; pet_x = (i16)(pet_x + vel_x); }
        if (scene_ms == 1200 + FRIEND_MS - 400) burst(P_HEART, SCREEN_W / 2 + 90, 150, 3);   // hug
        changed = true;
        break;
    case SC_RETURN:                        // in from the left, then a happy hello
        facing = 1;
        if (pet_x < 0) {
            vel_x = (i8)(pet_x + 15 > 0 ? -pet_x : 15);
            pet_x = (i16)(pet_x + vel_x);
            if (pet_x == 0) burst(P_HEART, SCREEN_W / 2 + 42, 112, 4);
        }
        changed = true;
        break;
    case SC_HOME: {
        if (!visit_due) visit_due = clock_ms + VISIT_FIRST_MS;       // a butterfly drops by now and then
        if (!visitor && due(visit_due)) { visitor = 1; visit_start = clock_ms; did |= DID_BUTTERFLY; }
        if (visitor) {
            u32 t = clock_ms - visit_start;
            if (t >= 1000 && t < 1100 && idle_act == IDLE_NONE) { idle_act = IDLE_BLINK; idle_end = clock_ms + 160; }
            if (t >= VISIT_MS) { visitor = 0; visit_due = clock_ms + VISIT_EVERY_MS; }
            changed = true;
        }
        if (greeting) { if (due(greet_end)) greeting = 0; changed = true; }
        if (memory_new) {                  // the day's picture floats up to the album (via the name)
            if (!memory_at) memory_at = stamp();
            if (since(memory_at) >= MEMORY_SHOW_MS) memory_new = 0;
            changed = true;
        }
        if (petting && due(pet_react_end)) { petting = 0; changed = true; }
        if (party == PARTY_KID && !party_arg && clock_ms + KID_PARTY_MS - party_end >= KID_SONG_MS) {
            party_arg = 1;                 // the song is over: she wishes the child a happy birthday
            cue(SFX_CHEER, V_KID_BDAY);
            burst(P_CONFETTI, SCREEN_W / 2 + pet_x, 150, 8);
        }
        if (party && due(party_end)) party = 0;
        check_life();
        if (party) changed = true;
        if (petting || greeting || party) break;
        Mood m = mood();
        bool lively = (m == M_HAPPY || m == M_IDLE) && !bedtime();   // needy or sleepy: stay put and blink
        if (!lively && idle_act >= IDLE_WALK) { idle_act = IDLE_NONE; changed = true; }
        // Every second lively idle moment can be a trick she has learned, taking turns, at most
        // one per TRICK_GAP_MS. A trick she has just learned comes first (with a burst of stars).
        // Calm mode skips the hopping and spinning ones.
        // (Turning is drawn by render from idle_end; `facing` itself never changes during a trick.)
        u8 can[TRICKS];
        int known = 0;
        for (int k = 0; k < tricks(); k++) if (!calm() || TRICK_CALM[k]) can[known++] = (u8)k;
        if (idle_act == IDLE_NONE && due(idle_next) && lively && known && !visitor && (++idle_count & 1) == 0 &&
            (!trick_at || since(trick_at) >= TRICK_GAP_MS)) {
            (void)crandom();               // the same random sequence as an ordinary idle moment
            int k = can[trick_next++ % known];
            if (s.tricks_seen < tricks()) {        // show off the newest one first
                for (int j = known - 1; j >= 0; j--) if (can[j] >= s.tricks_seen) { k = can[j]; break; }   // the newest
                s.tricks_seen = (u8)tricks();
                want_save = 1;
                burst(P_STAR, SCREEN_W / 2 + pet_x, 150, 5);
            }
            idle_act = (u8)(IDLE_HUM + k);
            idle_end = clock_ms + TRICK_MS[k];
            trick_at = stamp();
            changed = true;
        } else if (idle_act == IDLE_NONE && due(idle_next) && lively && !visitor && match_due()) {
            idle_act = IDLE_MATCH;         // the TV on the side with more room, and she turns to it
            idle_end = clock_ms + MATCH_MS;
            match_at = stamp();
            facing = (i8)(pet_x >= 0 ? -1 : 1);
            changed = true;
        } else if (idle_act == IDLE_NONE && due(idle_next)) {
            u32 r = crandom() % 100;
            if (r < 40 || !lively) {
                idle_act = IDLE_BLINK;
                idle_end = clock_ms + 160;
            } else if (r < 80) {
                int t = (int)(crandom() % (2 * WALK_RANGE / WALK_SPEED + 1)) * WALK_SPEED - WALK_RANGE;
                if (iabs(t - pet_x) < 12) t = pet_x > 0 ? -WALK_RANGE : WALK_RANGE;
                walk_to = (i16)t;
                facing = (i8)(t > pet_x ? 1 : -1);
                idle_act = IDLE_WALK;
            } else {
                idle_act = IDLE_HOP;
                idle_end = clock_ms + 600;
            }
            changed = true;
        }
        if (idle_act == IDLE_WALK) {
            int d = walk_to - pet_x;
            vel_x = (i8)(d > 0 ? (d < WALK_SPEED ? d : WALK_SPEED) : (d < -WALK_SPEED ? -WALK_SPEED : d));
            pet_x = (i16)(pet_x + vel_x);
            if (pet_x == walk_to) idle_act = IDLE_NONE;
            changed = true;
        } else if (idle_act >= IDLE_HUM && !due(idle_end)) {   // a trick in progress
            int k = idle_act - IDLE_HUM, len = TRICK_MS[k];
            u32 p = clock_ms - (idle_end - len);
            bool foal = stage() == STAGE_FOAL;
            int mx = SCREEN_W / 2 + pet_x + facing * (foal ? 52 : 78), my = foal ? 230 : 190;   // her mouth
            switch (idle_act) {
            case IDLE_HUM:     if (p % 400 == 0) burst(P_NOTE, mx, my, 1); break;   // notes float up
            case IDLE_BUBBLES: if (p % 200 == 0) burst(P_BUBBLE, mx, my + 10, 1); break;
            case IDLE_BOW:     if (p == (u32)len - 200) burst(P_SPARKLE, mx, my + 40, 3); break;
            case IDLE_DANCE:   if (p == (u32)len / 2 - 100 || p == (u32)len - 200) burst(P_SPARKLE, SCREEN_W / 2 + pet_x, 300, 3); break;
            case IDLE_RAINBOW: if (p == (u32)len - 300) burst(P_SPARKLE, SCREEN_W / 2 + pet_x, 150, 4); break;
            case IDLE_SHOW:    if (p == (u32)len / 2) burst(P_CONFETTI, SCREEN_W / 2 + pet_x, 200, 8); break;
            }
            changed = true;
        } else if (idle_act == IDLE_MATCH && !due(idle_end)) {   // the match: a goal, and she cheers
            u32 p = clock_ms - (idle_end - MATCH_MS);
            if (p >= MATCH_GOAL_MS && p < MATCH_GOAL_MS + STEP_MS) burst(P_CONFETTI, SCREEN_W / 2 + pet_x, 160, 8);
            changed = true;
        } else if (idle_act != IDLE_NONE && due(idle_end)) {
            idle_act = IDLE_NONE;
            changed = true;
        }
        if (idle_act == IDLE_NONE && changed && due(idle_next))
            idle_next = clock_ms + 3000 + crandom() % 4000;
        break;
    }
    case SC_MUSIC:                         // after a pause she sings the little tune back, once
        if (note_count && !echo_i && scene_ms - last_note_ms >= ECHO_WAIT_MS) {
            echo_i = 1;
            echo_next = scene_ms;
            set_echo(notes, note_count);   // the whole tune as one cue: no note lost to a long tick
            cue(SFX_ECHO);
        }
        if (echo_i && scene_ms >= echo_next) {
            if (echo_i <= note_count) {
                burst(P_NOTE, SCREEN_W / 2 + 30, 130, 1);
                echo_i++;
                echo_next = scene_ms + ECHO_GAP_MS;
            } else {
                echo_i = 0;
                note_count = 0;
            }
        }
        changed = true;
        break;
    case SC_CLOUD: {
        // Steered by touch/buttons, or by tilting the toy. Tilt maps continuously past a small dead zone (no
        // jump at its edge), the smoothing is light (it lagged ~400 ms), and the cloud closes half the gap a
        // step, up to CLOUD_SPEED (it crawled at 80 px/s, a feather could not be caught across the screen).
        int target = walk_to, t = steer();
        if (t) target = SCREEN_W / 2 + t * 120 / (100 - TILT_DEAD);
        int d = target - cloud_x, v = d / 2;
        if (!v && d) v = d > 0 ? 1 : -1;
        if (v > CLOUD_SPEED) v = CLOUD_SPEED;
        if (v < -CLOUD_SPEED) v = -CLOUD_SPEED;
        int nx = cloud_x + v;
        if (nx < 64) nx = 64;
        if (nx > 304) nx = 304;
        cloud_vx = (i16)(nx - cloud_x);
        cloud_x = (i16)nx;
        for (int i = 0; i < FEATHERS; i++) {
            Feather& f = fea[i];
            if (f.state == 0 && scene_ms >= (u32)i * FEATHER_EVERY_MS) f.state = 1;
            if (f.state != 1) continue;
            f.y = (i16)(f.y + FEATHER_FALL);
            if (f.y >= CLOUD_Y - 10 && f.y < CLOUD_Y - 10 + FEATHER_FALL && iabs(f.x - cloud_x) <= CLOUD_CATCH) {
                f.state = 2;               // lands softly on the cloud
                landed++;
                burst(P_SPARKLE, f.x, CLOUD_Y - 12, 2);
                if (!land_cue_at || (u32)(clock_ms - land_cue_at) >= 500) { cue(SFX_LAND); land_cue_at = clock_ms; }
            } else if (f.y >= 380) {
                f.state = 3;               // drifts to the grass: no loss, just a feather on the floor
            }
        }
        changed = true;
        break;
    }
    case SC_MARBLE: {
        // The tilt is not where the ball goes but how hard it is pushed: it speeds up, rolls on, slows by
        // friction and bounces softly off the ends. By touch, the plank leans by itself to roll it to that third.
        changed = true;
        if (hole_rest) {                   // resting in the hole: a moment to cheer, then the hole moves on
            cloud_vx = 0;
            steer();
            if (--hole_rest) break;
            static const short SPOTS[5] = {64, 124, 184, 244, 304};
            hole_x = SPOTS[((hole_x - 64) / 60 + 2 + (int)(crandom() % 2)) % 5];   // two or three spots along
            break;
        }
        int t = steer();
        if (t) walk_to = 0;                // tilting takes over from the touched spot
        else if (walk_to) {                // roll there and brake in time, as a careful hand would
            t = walk_to - cloud_x - roll_v / 4;
            if (t > 90) t = 90;
            if (t < -90) t = -90;
        }
        lean = (i16)t;
        int v = (roll_v + t * MARBLE_ACC / 90) * 7 / 8, was = cloud_x;
        int nx = roll_x + v;
        if (nx < MARBLE_X0 * 16 || nx > MARBLE_X1 * 16) {   // a soft bounce: half the speed back, or it just rests
            nx = nx < MARBLE_X0 * 16 ? MARBLE_X0 * 16 : MARBLE_X1 * 16;
            if (v > 96 || v < -96) burst(P_SPARKLE, nx / 16 + (v > 0 ? 14 : -14), MARBLE_Y - 20, 1);
            v = -v / 2;
            if (v > -48 && v < 48) v = 0;
        }
        int hx = hole_x;                   // rolled over the hole (however fast): in it goes
        if (iabs(nx / 16 - hx) <= MARBLE_CATCH || (was < hx) != (nx / 16 < hx)) {
            nx = hx * 16;
            v = 0;
            hole_rest = MARBLE_REST;
            if (landed < 255) landed++;
            burst(P_RING, hx, MARBLE_Y - 14, 1);
            burst(P_SPARKLE, hx, MARBLE_Y - 30, 3);
            cue(SFX_POP);
        }
        roll_x = (i16)nx;
        roll_v = (i16)v;
        cloud_x = (i16)(nx / 16);
        cloud_vx = (i16)(cloud_x - was);
        break;
    }
    case SC_BALLOON: {
        // The tilt is the wind: it sets how fast the balloon drifts, and the balloon takes a moment to follow.
        // Held level it hovers where it is (no drifting back), until a touch or a button names a third.
        int t = steer(), want = 0, d = walk_to - cloud_x;
        if (t) { want = t * BALLOON_SPEED / 90; walk_to = 0; }
        else if (walk_to) want = d > 4 * BALLOON_SPEED ? BALLOON_SPEED : d < -4 * BALLOON_SPEED ? -BALLOON_SPEED : d / 4;
        int v = (cloud_vx * 2 + want) / 3;
        if (!v && want) v = want > 0 ? 1 : -1;
        int nx = cloud_x + v;
        if (nx < 64) nx = 64;
        if (nx > 304) nx = 304;
        cloud_vx = (i16)(nx - cloud_x);
        cloud_x = (i16)nx;
        for (int i = 0; i < FEATHERS; i++) {   // rings: 0 waiting, 1 coming down, 2 flown through, 3 drifting off, 4 gone
            Feather& f = fea[i];
            if (f.state == 0 && scene_ms >= (u32)i * FEATHER_EVERY_MS) f.state = 1;
            if (f.state != 1 && f.state != 3) continue;
            f.y = (i16)(f.y + FEATHER_FALL);
            if (f.state == 1 && f.y >= RING_AT) {
                if (iabs(f.x - cloud_x) <= CLOUD_CATCH) {
                    f.state = 2;           // through the ring: its star comes along
                    landed++;
                    burst(P_RING, f.x, RING_AT, 1);
                    burst(P_SPARKLE, f.x, RING_AT, 2);
                    cue(SFX_NOTE1 + (landed - 1) % 3);
                } else f.state = 3;        // no loss: the ring just drifts on down
            }
            if (f.y >= SCREEN_H + 20) f.state = 4;
        }
        changed = true;
        break;
    }
    case SC_VOLLEY:
        if (v_done_at) break;
        v_t += STEP_MS;
        if (v_stage == VS_READY && v_t >= VOLLEY_READY) { v_stage = VS_IN; v_t = 0; cue(SFX_POP); }   // her serve
        else if (v_stage == VS_IN && v_t > (u32)v_fly + VOLLEY_LATE) { v_stage = VS_DROP; v_t = 0; v_streak = 0; }
        else if (v_stage == VS_OUT && v_t >= v_fly) { volley_next(true); if (!v_done_at) cue(SFX_POP); }
        else if (v_stage == VS_DROP && v_t >= VOLLEY_DROP) volley_next(false);
        changed = true;
        break;
    case SC_SLEEP:
        if (!tucked && scene_ms >= TUCK_MS) { tucked = 1; tuck_ms = TUCK_MS; burst(P_HEART, 150, 250, 2); }
        if (dream()) changed = true;
        break;
    case SC_EAT:                           // crumbs fly on every bite
        if ((scene_ms / STEP_MS) % 3 == 0) burst(P_CRUMB, 278, 326, 2);
        break;
    case SC_WASH:
        if ((scene_ms / STEP_MS) % 2 == 0) burst(P_BUBBLE, 110 + (int)(crandom() % 150), 300, 1);
        if (!celebrated && scene_ms + 700 >= WASH_MS) {   // squeaky clean
            burst(P_SPARKLE, SCREEN_W / 2, 220, 5);
            celebrated = 1;
        }
        changed = true;
        break;
    case SC_GAME:
        for (int i = 0; i < GAME_TARGETS; i++) {
            tgt[i].y = (i16)(tgt[i].y + tgt[i].vy);
            if (tgt[i].y < 70) spawn_target(i, SCREEN_H + 20 + (int)(crandom() % 40));
        }
        changed = true;
        break;
    }
    if (changed) dirty = 1;
}

// Life time: whatever is left after the egg hatches counts as the unicorn's life.
bool Game::counts_as_play() const {
    return s.hatched && scene != SC_EGG && scene != SC_HATCH && scene != SC_LEAVE && scene != SC_AWAY &&
           scene != SC_RETURN && scene != SC_SETTINGS && scene != SC_ASK;   // her question is not play
}

void Game::advance(u32 ms) {
    clock_ms += ms;
    scene_ms += ms;
    anim_ms += ms;
    idle_ms += ms;
    save_ms += ms;
    if (screen_on) {                       // screen time, reset by a long enough break
        dark_ms = 0;
        if (counts_as_play() && !greeting) play_ms += ms;   // a hello is not play
    } else {
        dark_ms += ms;
        if (dark_ms >= REST_RESET_MS) play_ms = 0;
    }
    bool out = scene == SC_AWAY || (scene == SC_ASK && r_back == SC_AWAY);   // (a question from her break: still out)
    if (out && away_ms && !(s.away_until && utc_s))   // no clock: count powered time
        away_ms = away_ms > ms ? away_ms - ms : 0;
    u32 grow = 0;
    if (!s.hatched) {
        if (scene == SC_EGG && bedtime() != BED_SLEEP) s.egg_ms += ms;   // nor the picker, nor the night
        if (s.egg_ms >= EGG_HATCH_MS && scene == SC_EGG) { grow = s.egg_ms - EGG_HATCH_MS; hatch(); }
    } else {
        grow = ms;
    }
    minute_ms += grow;
    while (minute_ms >= 60000) {
        minute_ms -= 60000;
        minute();
        if (rested()) {                    // slept enough: wakes up by herself
            s.stat[HAPPY] = (u16)clamp(s.stat[HAPPY] + TREAT_HAPPY);
            want_save = 1;
            wake();
        }
    }
    sec_ms += grow;
    while (sec_ms >= 1000) { sec_ms -= 1000; s.age_s++; }
    if (scene == SC_SLEEP) {               // a short nap already helps
        sleep_ms += ms;
        if (!napped && sleep_ms >= NAP_MS) {
            napped = 1;
            s.stat[ENERGY] = (u16)clamp(s.stat[ENERGY] + NAP_BONUS);
            dirty = 1;
            if (s.stat[ENERGY] >= MAX_STAT && !bed_locked()) { want_save = 1; wake(); }
        }
    }
}

void Game::scene_timers() {
    switch (scene) {
    case SC_EAT: case SC_WASH:
        if (scene_ms >= (scene == SC_WASH ? WASH_MS : ACTION_MS)) {
            bool washed = scene == SC_WASH;
            go(SC_HOME);
            if (washed) bath_question();
        }
        break;
    case SC_GAME:
        if (scene_ms >= GAME_MS) {         // joy does not depend on the score: stars are just counted
            want_save = 1;
            go(SC_PLAY);                   // celebration: jump after the ball, star count shown
            cue(SFX_CHEER);
            burst(P_CONFETTI, SCREEN_W / 2, 180, 8);
        }
        break;
    case SC_HOME:                          // enough screen time: she has things to do (or, at bedtime, sleep)
        if (play_ms >= play_limit_ms()) { if (bedtime()) doze(true); else start_leave(); }
        else if (plugged && idle_ms >= LOUNGE_IDLE_MS && !party && !greeting && !memory_new && !petting)
            go(SC_LOUNGE);                 // still on the charger: back to the lounger
        break;
    case SC_LOUNGE:
        if (play_ms >= play_limit_ms()) { if (bedtime()) doze(false); else start_leave(); }
        break;
    case SC_LEAVE:
        if (scene_ms >= LEAVE_MS) {
            away_ms = break_ms();
            s.away_until = utc_s ? utc_s + break_ms() / 1000 : 0;   // in UTC: summer time cannot cut it
            want_save = 1;                 // saved right away, so a power cut is no shortcut
            idle_ms = 0;
            pet_x = 0;
            go(SC_AWAY);
        }
        break;
    case SC_AWAY:                          // back as soon as someone is looking
        if (away_ms == 0 && screen_on) { come_back(); }
        break;
    case SC_RETURN:
        if (scene_ms >= RETURN_MS) {
            play_ms = 0;
            want_save = 1;
            go(SC_HOME);
            idle_next = clock_ms + 3000;   // settle in before wandering off again
        }
        break;
    case SC_PLAY:   if (scene_ms >= CELEBRATE_MS) go(SC_HOME); break;
    case SC_FEED:   if (scene_ms >= FEED_PICK_MS) eat(sel); break;
    case SC_TOYS: case SC_MUSIC: case SC_CLOUD: case SC_DRESS: case SC_MARBLE: case SC_BALLOON: case SC_MATH:
    case SC_PAIRS: case SC_LETTER: case SC_SPELL: case SC_VOLLEY:
        if (scene == SC_SPELL && w_done_at) { if (clock_ms - w_done_at >= MATH_DONE_MS) go(SC_HOME); break; }
        if (scene == SC_SPELL && w_word_at && clock_ms - w_word_at >= SPELL_NEXT_MS) {
            if (++w_n < SPELL_ROUND) spell_new();
            else {                         // the round: a star for two words with no slip, longer words next time
                w_done_at = clock_ms ? clock_ms : 1;
                s.stat[HAPPY] = (u16)clamp(s.stat[HAPPY] + TREAT_HAPPY);
                if (w_right >= 2) add_star();
                if (w_right == SPELL_ROUND && w_level < 2) w_level++;
                else if (w_right == 0 && w_level > 0) w_level--;
                burst(P_CONFETTI, SCREEN_W / 2, 200, 10);
                cue(SFX_CHEER);
                want_save = 1;
            }
            break;
        }
        if (scene == SC_VOLLEY && v_done_at) { if (clock_ms - v_done_at >= MATH_DONE_MS) go(SC_HOME); break; }
        if (scene == SC_PAIRS && p_done_at) { if (clock_ms - p_done_at >= PAIRS_DONE_MS) go(SC_HOME); break; }
        if (scene == SC_PAIRS && p_peek_at && clock_ms - p_peek_at >= PAIRS_PEEK_MS) {   // not a pair: back over
            p_up &= (u16)~(1u << p_first | 1u << p_second);
            p_first = p_second = 0xFF;
            p_peek_at = 0;
            dirty = 1;
        }
        if ((scene == SC_MATH || scene == SC_LETTER) && m_done_at && clock_ms - m_done_at >= MATH_DONE_MS) { go(SC_HOME); break; }
        if ((scene == SC_MATH || scene == SC_LETTER) && m_right_at && !m_done_at && clock_ms - m_right_at >= MATH_NEXT_MS) {
            if (++m_n < MATH_ROUND) { if (scene == SC_MATH) math_new(); else letter_new(); }
            else {                         // the round: a cheer, happier, harder next time if it went well
                m_done_at = clock_ms ? clock_ms : 1;
                s.stat[HAPPY] = (u16)clamp(s.stat[HAPPY] + TREAT_HAPPY);
                if (m_right >= 3) add_star();   // a good round earns a star like a routine's yes
                u8& lv = scene == SC_MATH ? m_level : l_level;
                if (m_right >= 4 && lv < 2) lv++;
                else if (m_right <= 2 && lv > 0) lv--;
                burst(P_CONFETTI, SCREEN_W / 2, 200, 10);
                cue(SFX_CHEER);
                want_save = 1;
            }
            break;
        }
        if (play_ms >= play_limit_ms() ||                                  // time's up / nobody playing
            (!tilt_game(scene) && idle_ms >= MODE_IDLE_MS) ||              // (tilting counts as playing)
            (scene == SC_MUSIC && scene_ms >= MUSIC_MS)) { go(SC_HOME); break; }
        if (tilt_game(scene) && scene_ms >= CLOUD_MS) {                   // the same happy end for all
            burst(P_CONFETTI, cloud_x, CLOUD_Y - 20, 6);
            go(SC_HOME);
        }
        break;
    case SC_SETTINGS: {                     // a grown-up walked away: closed once the screen is dark, so the
        bool setup = wifi_stage > WST_OFF && wifi_stage < WST_OK;   // child never wakes into them (not while
        if (screen_on || setup || update_busy()) break;             // a WiFi setup or an update is under way)
        if (wifi_stage >= WST_OK) wifi_request(WREQ_STOP);          // a result nobody read: as if TAMAM
        leave_settings();
        break;
    }
    case SC_REFUSE: if (scene_ms >= REFUSE_MS) go(SC_HOME); break;
    case SC_ASK:                            // nobody answered in time: the buttons; nobody pressed: as if silent
        if (r_stage <= RS_LISTEN && since(r_at) >= R_LISTEN_MS) {
            listen_req = LREQ_CANCEL;
            r_stage = RS_BUTTONS; r_at = stamp(); r_sel = 0; dirty = 1;
        } else if (r_stage == RS_BUTTONS && since(r_at) >= R_BUTTONS_MS) listen_result(ANS_SILENT);
        else if (r_stage == RS_REPLY && since(r_at) >= R_REPLY_MS) routine_done();
        break;
    case SC_ALBUM:  if (idle_ms >= ALBUM_IDLE_MS || play_ms >= play_limit_ms()) go(SC_HOME); break;
    case SC_HATCH:  if (scene_ms >= HATCH_MS) go(SC_HOME); break;
    case SC_INFO:   if (scene_ms >= INFO_MS) go(SC_HOME); break;
    case SC_SLEEP:                          // rested (or topped up by the debug slider), once tucked in
        if (rested()) { want_save = 1; wake(); }
        break;
    }
}

// Fixed-step simulation: the world only moves in whole STEP_MS steps, so one big tick and any
// mix of small ones end in exactly the same state. While the screen is dark at home or asleep
// nothing visible can happen, so that time is fast-forwarded in one go (hours of light-sleep).
u32 Game::tick(u32 dt) {
    for (u32 left = dt;;) {                // in pieces of at most an hour: acc_ms can never wrap
    u32 d = left > 3600000u ? 3600000u : left;
    left -= d;
    acc_ms += d;
    while (acc_ms >= STEP_MS) {
        if (s.hatched) { check_bedtime(); check_routine(); acc_news(); check_poll(); }   // every step (dark fast-forward too)
        if (!screen_on && s.hatched && (scene == SC_HOME || scene == SC_SLEEP || scene == SC_AWAY ||
                                        scene == SC_LOUNGE)) {
            u32 n = acc_ms - acc_ms % STEP_MS;
            if (scene == SC_SLEEP && !napped && sleep_ms < NAP_MS && n > NAP_MS - sleep_ms)
                n = NAP_MS - sleep_ms;     // stop exactly at the nap, like small steps would
            advance(n);
            acc_ms -= n;
            continue;
        }
        advance(STEP_MS);
        acc_ms -= STEP_MS;
        scene_timers();
        if (screen_on) step();             // cosmetics only run while someone can see them
        bool busy = scene == SC_EAT || scene == SC_PLAY || scene == SC_WASH || scene == SC_HATCH ||
                    scene == SC_GAME || scene == SC_LEAVE || scene == SC_RETURN || scene == SC_ASK ||
                    (scene == SC_SETTINGS && set_page == PG_WSESSION && wifi_stage > WST_OFF &&
                     wifi_stage < WST_OK) ||      // QR up or joining: stay lit; a result may go dark
                    (scene == SC_SETTINGS && set_page == PG_UPDATE && update_busy()) ||   // checking, downloading
                    lamp_on();                    // the night light: lit (and slowly dimming) a while after bedtime
        u32 off = scene == SC_AWAY ? AWAY_SCREEN_OFF_MS : SCREEN_OFF_MS;
        if (screen_on && !busy && idle_ms >= off) { screen_on = 0; visitor = 0; visit_due = 0; }
    }
    if (!left) break;
    }

    u32 period = 900;                      // breathing
    switch (scene) {
    case SC_EAT: case SC_WASH: case SC_PLAY: case SC_GAME: case SC_HATCH: period = 300; break;
    case SC_EGG: period = 500; break;
    case SC_HOME: if (idle_act == IDLE_WALK) period = 250; else if (idle_act >= IDLE_HOP) period = 300; break;
    }
    u8 f = (u8)((anim_ms / period) & 1);
    if (f != frame) { frame = f; dirty = 1; }

    u32 flags = 0;
    if (save_ms >= AUTOSAVE_MS) { save_ms = 0; want_save = 1; }
    if (want_save) { flags |= F_SAVE; want_save = 0; }
    if (want_clock) { flags |= F_CLOCK; want_clock = 0; }
    if (wifi_req) flags |= F_WIFI;         // the platform clears wifi_req once it has taken it
    if (update_req) flags |= F_UPDATE;     // the same for update_req
    if (listen_req) flags |= F_LISTEN;     // the platform clears listen_req once it has taken it
    if (quiet()) { sfx = voice = 0; rclip = lclip = 0; }   // muted, or her bedtime (bed time to wake-up): silent
    if (sfx || voice || rclip) flags |= F_SOUND;
    if (screen_on) {
        flags |= F_SCREEN_ON;
        // render() interpolates between steps (acc_ms), so anything that moves wants a fresh
        // frame on every call; the info screen is a still picture
        // the update page while flash is written: only when the progress moves (writes stall PSRAM)
        bool still = scene == SC_INFO || (scene == SC_HOME && panel) ||   // (nine photos in PSRAM: not 30 times a second)
                     (scene == SC_SETTINGS && set_page == PG_UPDATE && update_stage >= UST_DOWNLOADING &&
                      update_stage <= UST_RESTARTING);
        if (dirty || !still) { flags |= F_REDRAW; dirty = 0; }
    }
    return flags;
}


// ---- her daily routine ----------------------------------------------------------------------------
// tools/routines.py SCHEDULE: the hour after waking, 90 to 30 minutes before bedtime, set times, and the
// open question late in the evening. Each question once a day (asked = saved at once, so a power cut does
// not ask again), one more try 10 minutes later if the answer was unclear or silent; at random moments at
// least Q_GAP_MIN apart; only at home or on the lounger, never at bedtime, muted, or with an untrusted clock.

static u32 mix(u32 x) { x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16; return x; }
static int bits(u32 v) { int n = 0; for (; v; v &= v - 1) n++; return n; }
enum { BAG_YES = Q_COUNT, BAG_NO = 2 * Q_COUNT, BAG_UNCLEAR = 3 * Q_COUNT, BAG_REPLY, BAG_SILENT, BAG_GREET, BAGS };
static_assert(BAGS <= (int)(sizeof(((Game*)0)->bag) / sizeof(u16)), "a shuffle bag per list");
static const u32 GREET_BIT = 1u << Q_COUNT;   // r_done: the morning hello is done

// day: a local day, -1 = unknown (then only holiday mode counts)
bool Game::holiday_on(int day) const {
    if (s.opts & OPT_HOLIDAY) return true;
    for (int i = 0; day >= 0 && i < HOL_MAX; i++)
        if (s.hol[i][0] && day >= s.hol[i][0] && day <= s.hol[i][1]) return true;
    return false;
}
bool Game::free_on(int day) const { return (day >= 0 && calendar((u32)day * 86400u + 1).wday >= 5) || holiday_on(day); }
int Game::wake_on(int day) const { return clock_min(free_on(day) ? T_WAKE_WE : T_WAKE); }
static int day_or_unknown(const Cal& c) { return c.known ? c.day : -1; }
bool Game::holiday() const { return holiday_on(day_or_unknown(today())); }
bool Game::free_day() const { return free_on(day_or_unknown(today())); }
int Game::wake_min() const { return wake_on(day_or_unknown(today())); }

// Her routine day runs from one wake-up to the next, so a wake-up or a bedtime near midnight keeps its whole
// morning (or evening) on one day. -1: no trusted clock. *min: minutes since that day's midnight, so after
// midnight 1440 and more.
int Game::rday_now(int* min) const {
    Cal c = today();
    if (!c.known) return -1;
    bool before = c.minute < wake_on(c.day);
    if (min) *min = c.minute + (before ? 1440 : 0);
    return c.day - (before ? 1 : 0);
}
int Game::clock_min(int t) const {
    int tens = t == T_BED ? s.bed10 : t == T_WAKE ? s.wake10 : s.wake_we10;
    return tens * 10 + (s.min_ones >> 4 * t & 15);
}
void Game::set_clock_min(int t, int m) {
    u8 tens = (u8)(m / 10);
    if (t == T_BED) s.bed10 = tens; else if (t == T_WAKE) s.wake10 = tens; else s.wake_we10 = tens;
    s.min_ones = (u16)((s.min_ones & ~(15 << 4 * t)) | (m % 10) << 4 * t);
}
int Game::stars_today() const { return rday_now() >= 0 && rday_now() == s.r_day ? bits(s.week[s.r_day % 7]) : 0; }

// When question q is asked: its QWhen; a parents' own one from custom.bin, never (QW_CUSTOM) while its slot is
// empty or the clips are not there.
static int q_when(const Game& g, int q) {
    if (Q_WHEN[q] != QW_CUSTOM) return Q_WHEN[q];
    const Custom& c = g.custom[q - Q_C1];
    return g.has_custom && c.when ? c.when - 1 : QW_CUSTOM;
}
static bool custom_ok(const Custom& c) {
    return c.when >= 1 && c.when <= 1 + QW_AT && c.when != 1 + QW_PM_LAST && c.days <= QD_SUNDAY && c.at < 1440;
}

// When question q may be asked today, [from, to) in minutes of the day; false if not today.
static bool q_window(const Game& g, int q, int day, int* from, int* to) {
    int wake = g.wake_on(day), bed = g.clock_min(T_BED);
    if (bed < wake) bed += 1440;           // a bedtime after midnight: her evening runs on past 24:00
    bool own = Q_WHEN[q] == QW_CUSTOM;
    int at = own ? g.custom[q - Q_C1].at : Q_AT[q], days = own ? g.custom[q - Q_C1].days : Q_DAYS[q];
    switch (q_when(g, q)) {
    case QW_AM: *from = wake; *to = wake + 60; break;
    case QW_PM: case QW_PM_LAST: *from = bed - 90; *to = bed - 30; break;
    case QW_AT: *from = at; *to = at + Q_AT_WINDOW_MIN; break;
    case QW_WASH: case QW_SUGGEST: case QW_CHAT: case QW_CUSTOM: return false;   // not on the clock (bath_question,
                                           // now_and_then), or an empty slot of the parents' own
    default: *from = bed - 30 > 19 * 60 ? bed - 30 : 19 * 60; *to = bed - 5; break;   // what made you happy
    }
    bool school = !g.free_on(day);
    int wday = calendar((u32)day * 86400u).wday;   // 0 = Monday
    if ((days == QD_SCHOOL && !school) || (days == QD_FREE && school) || (days == QD_WEEKEND && wday < 5) ||
        (days == QD_SUNDAY && wday != 6) || (g.s.q_off >> q & 1)) return false;
    // on the routine day's axis, [wake, wake + 1440): a window before the wake-up is after the next midnight
    if (*to <= wake) { *from += 1440; *to += 1440; }
    if (*from < wake) *from = wake;
    if (*to > wake + 1440) *to = wake + 1440;
    return *from < *to;
}
static int q_group(const Game& g, int q) { int w = q_when(g, q); return w == QW_PM_LAST ? QW_PM : w; }

// The minute question q is first due today: the questions of the morning (or the evening) come in an order
// shuffled by the day, at random moments at least Q_GAP_MIN apart, the last-of-the-evening one last; the
// others at their time. Worked out from the day alone, so a reboot gets the same plan.
static int q_plan(const Game& g, int q, u32 day) {
    int from, to;
    if (!q_window(g, q, (int)day, &from, &to)) return -1;
    int grp = q_group(g, q);
    if (grp == QW_AT) return from;
    if (grp == QW_OPEN) return from + (int)(mix(day * 131u + 7) % (u32)((to - from) / 2 + 1));
    int mem[Q_COUNT], n = 0, a, b;
    u32 key[Q_COUNT];
    for (int k = 0; k < Q_COUNT; k++)
        if (q_group(g, k) == grp && q_window(g, k, (int)day, &a, &b)) {
            // the parents' own after hers (a full morning drops theirs, never a habit), the last of the evening last
            u32 kk = Q_WHEN[k] == QW_PM_LAST ? 0xFFFFFFFFu : Q_WHEN[k] == QW_CUSTOM ? 0x80000000u + (u32)k
                   : mix(day * 977u + (u32)k) >> 1;
            int j = n++;
            for (; j > 0 && key[j - 1] > kk; j--) { key[j] = key[j - 1]; mem[j] = mem[j - 1]; }
            key[j] = kk; mem[j] = k;
        }
    int start = from + (grp == QW_AM ? 3 : 0);   // the morning hello comes first
    int slack = to - 1 - start - (n - 1) * Q_GAP_MIN;
    if (slack < 0) slack = 0;
    int off[Q_COUNT];
    for (int i = 0; i < n; i++) {               // n sorted random offsets: random moments, the gaps kept
        int o = (int)(mix(day * 31u + (u32)(i * 7 + grp)) % (u32)(slack + 1)), j = i;
        for (; j > 0 && off[j - 1] > o; j--) off[j] = off[j - 1];
        off[j] = o;
    }
    for (int i = 0; i < n; i++) if (mem[i] == q) return start + off[i] + i * Q_GAP_MIN;
    return -1;
}

void Game::routine_day(int day) {          // a new day: fresh questions; the week's stars move along
    u32 gap = s.r_day && day > s.r_day ? (u32)(day - s.r_day) : 7;   // the clock went back, or a first day: all
    for (u32 k = 1; k <= gap && k <= 7; k++) s.week[(s.r_day + k) % 7] = 0;
    s.r_day = (u16)day;
    s.r_asked = s.r_done = 0;
    for (int i = 0; i < Q_COUNT; i++) { set_ans(i, 0); r_first[i] = 0; }
    r_last = 0;
    r_waiting = 0;
    want_save = 1;
}

// now: the absolute minute (spacing, retries); day and m: the routine day and its minute (the windows)
int Game::question_due(u32 now, int day, int m) {
    if (r_last && now < r_last + Q_GAP_MIN) return -1;   // (a clock set back waits too: never two at once)
    for (int q = 0; q < Q_COUNT; q++) {
        u32 bit = 1u << q;
        int from, to;
        if ((s.r_done & bit) || !q_window(*this, q, day, &from, &to)) continue;
        if (r_waiting & bit) to += Q_LATE_MIN;   // it came due while she was busy: its window stays open longer
        if (s.r_asked & bit) {             // one more try, ten minutes after the first
            if (!r_first[q]) r_first[q] = now;   // asked before a reboot: ten minutes from now
            if (now >= r_first[q] + Q_REASK_MIN && m < to + Q_REASK_MIN) return q;
            continue;
        }
        int at = q_plan(*this, q, (u32)day);
        bool last = Q_WHEN[q] == QW_PM_LAST;
        if (m < at || m >= to + (last ? Q_REASK_MIN + Q_GAP_MIN : 0)) continue;   // (late: after the others' retries)
        if (last) {                        // the last of the evening waits while another may still come, retries too
            bool others = false;
            for (int k = 0; k < Q_COUNT; k++) {
                int a, b;
                others |= k != q && q_group(*this, k) == QW_PM && !(s.r_done >> k & 1) && q_window(*this, k, day, &a, &b) &&
                          m < b + ((s.r_asked >> k & 1) ? Q_REASK_MIN : 0) + ((r_waiting >> k & 1) ? Q_LATE_MIN : 0);
            }
            if (others) continue;
        }
        return q;
    }
    return -1;
}

void Game::check_routine() {
    routine_check();
    Cal c = today();
    int m, day = rday_now(&m);
    if (!routines_on() || day < 0) return;
    if (day != s.r_day) {
        if (day + 1 == s.r_day) return;    // the clock went back across a wake-up: wait, nothing is asked twice
        routine_day(day);
    }
    if (quiet()) return;                   // muted, or bedtime: nothing is asked, late or not
    u32 now = c.day * 1440u + c.minute;
    // Home, on the lounger or out with her friends (she pops in to ask, then goes back out). In a game,
    // a menu or the settings she waits: a question that comes due then is kept for later (r_waiting).
    if ((scene != SC_HOME && scene != SC_LOUNGE && scene != SC_AWAY) || (scene == SC_AWAY && scene_ms < 5000) ||
        party || greeting || memory_new || petting) {   // (not the moment she has said goodbye)
        if (scene != SC_LEAVE && scene != SC_ASK) { int q = question_due(now, day, m); if (q >= 0) r_waiting |= 1u << q; }
        return;
    }
    int wake = wake_on(day);
    if (!(s.r_done & GREET_BIT) && m >= wake && m < wake + 60) {   // good morning, with her name
        s.r_done |= GREET_BIT;
        want_save = 1;
        if (!screen_on) { screen_on = 1; idle_ms = dark_after(R_DARK_LINGER_MS + GREET_MS); }   // briefly
        say_clip(R_GREET, BAG_GREET);
        if (scene == SC_HOME) greet();
        return;
    }
    int q = question_due(now, day, m);
    if (q >= 0) ask(q);
    else if (scene == SC_HOME || scene == SC_LOUNGE) now_and_then(day, m, free_on(day));
}

// Now and then, never on the clock: one suggestion a day (coloring, Lego, a book, her dolls) in her free afternoon,
// and "how are you?" at most twice in any 7 days; both only at home (the platform looks for a known network, at most
// HOME_PROBES times a day), never right before a set-time question or right after another one.
bool Game::now_and_then(int day, int m, bool free) {
    Cal c = today();
    u32 now = c.day * 1440u + c.minute;
    if (r_last && now < r_last + Q_GAP_MIN) return false;
    int bed = clock_min(T_BED);
    if (bed < wake_on(day)) bed += 1440;
    int from = free ? 10 * 60 : 15 * 60, to = bed - 90 < 18 * 60 ? bed - 90 : 18 * 60;   // done before the evening ones
    if (to - from < 60 || m < from || m >= to) return false;
    for (int k = 0; k < Q_COUNT; k++) {    // the half hour before a set-time question (sport, water, dinner) stays clear
        int a, b;
        if (q_when(*this, k) == QW_AT && !(s.r_done >> k & 1) && q_window(*this, k, day, &a, &b) && m >= a - 30 && m < b) return false;
    }
    int pick = -1, span = to - from - 30;
    if (s.suggest_day != day && m >= from + (int)(mix((u32)day * 613u + 5) % (u32)span)) {
        int cand[ACT_COUNT], n = 0;
        for (int k = 0; k < Q_COUNT; k++) if (q_activity(k) && !(s.q_off >> k & 1)) cand[n++] = k;
        if (n) pick = cand[mix((u32)day * 29u + 1) % (u32)n];
    }
    bool chat_ok = s.chat_days[0] != day && (!s.chat_days[1] || day >= s.chat_days[1] + 7) && !(s.q_off >> Q_HOWAREYOU & 1);
    if (pick < 0 && chat_ok && mix((u32)day * 977u + 3) % 7 < 3 && m >= from + (int)(mix((u32)day * 331u + 9) % (u32)span))
        pick = Q_HOWAREYOU;                // about three days in seven, and the 7-day cap keeps it to two
    if (pick < 0) return false;
    if (!home_at || clock_ms - home_at >= HOME_FRESH_MS) {   // at home? ask the platform (and try again later)
        if (home_probe_day != day) { home_probe_day = (u16)day; home_probes = 0; }
        if (!home_req && home_probes < HOME_PROBES && (!home_req_at || clock_ms - home_req_at >= 30 * 60000u)) {
            home_req = 1; home_req_at = clock_ms ? clock_ms : 1; home_probes++;
        }
        return false;
    }
    if (pick == Q_HOWAREYOU) { s.chat_days[1] = s.chat_days[0]; s.chat_days[0] = (u16)day; }
    else s.suggest_day = (u16)day;
    ask(pick);
    s.r_done |= 1u << pick;                // one try: it is not on the clock
    return true;
}

// The one rule for a question under way: it goes on only while she may still ask it (routines on, that
// question on, not muted or at bedtime, a trusted clock, the same routine day). Checked every step, on an
// answer and after a page config; otherwise it ends, with its listening and her routine speech.
bool Game::question_may_continue() const {
    return routines_on() && !quiet() && !(s.q_off >> r_q & 1) && rday_now() >= 0 && rday_now() == s.r_day &&
           (r_q >= Q_COUNT || Q_WHEN[r_q] != QW_CUSTOM || q_when(*this, r_q) != QW_CUSTOM);   // (a routine just deleted)
}

void Game::set_custom(const Custom* t) {
    has_custom = t != nullptr;
    for (int c = 0; c < C_SLOTS; c++) {
        Custom n = t && custom_ok(t[c]) ? t[c] : Custom{0, 0, 0, 0};
        Custom& o = custom[c];
        if (o.when && (n.ver != o.ver || !n.when)) {   // reworded or deleted: today's asks and answer go
            int q = Q_C1 + c;
            u32 bit = 1u << q;
            s.r_asked &= ~bit; s.r_done &= ~bit; r_waiting &= ~bit;
            set_ans(q, 0); r_first[q] = 0;
            want_save = 1;
        }
        o = n;
    }
    routine_check();                       // the one on screen may just have gone
}
void Game::routine_check() {
    if (scene == SC_ASK ? !question_may_continue() : (rclip || r_said) && (!routines_on() || quiet() || rday_now() < 0))
        routine_cancel();
}

// One of the 10 variants of a list, never the same twice until all ten were said (a shuffle bag).
void Game::say_clip(int first, int list) {
    u16 used = bag[list];
    if ((used & 0x3FF) == 0x3FF) used = 0;   // all ten said: a new round, but not the last one first
    int pool[R_VARIANTS], n = 0;
    for (int i = 0; i < R_VARIANTS; i++)
        if (!(used >> i & 1) && !(used == 0 && bag_last[list] == i + 1)) pool[n++] = i;
    int v = pool[crandom() % (u32)n];
    bag[list] = (u16)(used | 1 << v);
    bag_last[list] = (u8)(v + 1);
    rclip = (u16)(first + v + 1);
    sfx = SFX_NONE;
    voice = V_NONE;
    voice_at = stamp();                    // her other lines keep their distance
    r_said = stamp();
}

static int bag_of(const u16* firsts, int q, int base) {   // a list two questions share has one bag
    int k = 0;
    while (firsts[k] != firsts[q]) k++;
    return base + k;
}

void Game::ask(int q) {
    u32 bit = 1u << q;
    Cal c = today();
    u32 now = c.day * 1440u + c.minute;
    if (s.r_asked & bit) s.r_done |= bit;  // the second try is the last
    else { s.r_asked |= bit; r_first[q] = now; }
    r_last = now;
    want_save = 1;
    r_back = scene;
    r_was_dark = !screen_on;
    screen_on = 1;
    idle_ms = 0;
    pet_x = 0;
    facing = 1;
    go(SC_ASK);
    r_q = (u8)q;
    r_stage = RS_ASK;
    r_at = stamp();
    r_sel = 0;
    say_clip(Q_ASK[q], q);
    listen_req = LREQ_LISTEN;              // the platform listens once she has finished asking
    listen_kind = q_open(q) ? LK_OPEN : LK_YESNO;
    listen_q = (u8)q;
}

void Game::listen_started() {
    if (scene == SC_ASK && r_stage == RS_ASK) { r_stage = RS_LISTEN; dirty = 1; }   // (the time limit runs on)
}

void Game::listen_result(int a) {
    if (scene != SC_ASK || r_stage == RS_REPLY) return;
    if (!question_may_continue()) { routine_cancel(); return; }
    if (a == ANS_NO_LISTENER) {            // nobody to understand her: the child answers with the buttons
        if (r_stage != RS_BUTTONS) { r_stage = RS_BUTTONS; r_at = stamp(); r_sel = 0; dirty = 1; }
        return;
    }
    if (a < ANS_YES || a > ANS_TAP_NO) return;
    int q = r_q;
    u32 bit = 1u << q;
    Cal c = today();
    if (c.known) set_ans(q, (u16)(a << 11 | c.minute));
    bool yes = a == ANS_YES || a == ANS_TAP_YES || (q_open(q) && a == ANS_SAID);
    if (q_open(q)) {                       // any answer is a good one; silence gets a kind word too
        s.r_done |= bit;
        say_clip(yes ? Q_YES[q] : Q_NO[q], yes ? (q == Q_HAPPY ? BAG_REPLY : bag_of(Q_YES, q, BAG_YES))
                                               : (q == Q_HAPPY ? BAG_SILENT : bag_of(Q_NO, q, BAG_NO)));
        if (yes) burst(P_HEART, SCREEN_W / 2, 150, 4);
    } else if (yes) {                      // a star for today (the habits), hearts for the rest
        s.r_done |= bit;
        say_clip(Q_YES[q], bag_of(Q_YES, q, BAG_YES));
        if (q_star(q)) {
            if (!(s.week[s.r_day % 7] & bit)) add_star();
            s.week[s.r_day % 7] |= (u16)bit;
            burst(P_STAR, SCREEN_W / 2, 150, 6);
            burst(P_CONFETTI, SCREEN_W / 2, 150, 4);
        } else burst(P_HEART, SCREEN_W / 2, 150, 4);
        r_act = (u8)q_activity(q);         // a yes to a suggestion: off she goes to do it too, once her reply is said
    } else if (a == ANS_NO || a == ANS_TAP_NO) {
        s.r_done |= bit;
        say_clip(Q_NO[q], bag_of(Q_NO, q, BAG_NO));
    } else {
        say_clip(R_UNCLEAR, BAG_UNCLEAR);  // she asks once more later (unless that was the second try)
    }
    if (r_stage <= RS_LISTEN) listen_req = LREQ_NONE;   // an answer that arrived ends any request still waiting
    r_stage = RS_REPLY;
    r_at = stamp();
    want_save = 1;
    dirty = 1;
}

// She may not go on (routine_check): the question ends without a word (its second try may still come), no
// routine clip is said, and LREQ_CANCEL tells the platform to stop listening and any routine clip it plays.
void Game::routine_cancel() {
    bool speaking = rclip || (r_said && since(r_said) < R_CLIP_MAX_MS);
    rclip = 0;
    r_said = 0;
    if (scene == SC_ASK || speaking) listen_req = LREQ_CANCEL;
    if (scene != SC_ASK) return;
    routine_done();
}

// Clean from her own bath she sometimes asks the child about theirs: one try, at most once a day and twice in
// any 7 days, never at bedtime or straight after another question.
void Game::bath_question() {
    int day = rday_now();
    if (!routines_on() || quiet() || day < 0 || day != s.r_day || (s.q_off >> Q_BATH & 1) || (s.r_asked >> Q_BATH & 1) ||
        party || greeting || memory_new || petting) return;
    Cal c = today();
    u32 now = c.day * 1440u + c.minute;
    if (r_last && now < r_last + Q_GAP_MIN) return;
    if (s.bath_days[1] && c.day < (u32)s.bath_days[1] + 7) return;   // twice this week already
    if (crandom() % 2) return;             // now and then, not after every bath
    s.bath_days[1] = s.bath_days[0];
    s.bath_days[0] = (u16)c.day;
    ask(Q_BATH);
    s.r_done |= 1 << Q_BATH;               // no second try: it is not on the clock
}

void Game::routine_done() {
    if (r_act) {                           // she said yes to coloring, Lego, a book or her dolls: so does the unicorn,
        s.away_act = r_act;                // and her break shows her at it (the child goes off to play too)
        r_act = 0;
        start_leave();
        return;
    }
    if (r_back == SC_AWAY) { sync_away(); if (away_ms) go(SC_AWAY); else come_back(); }   // back out to her friends, or home
    else go(r_back == SC_LOUNGE && plugged ? SC_LOUNGE : SC_HOME);
    if (r_was_dark) idle_ms = dark_after(R_DARK_LINGER_MS);   // she woke the screen: dark again soon
    idle_next = clock_ms + 3000;
}

void Game::routine_input(int type, int x, int y) {   // only the buttons answer; the question plays out
    if (r_stage != RS_BUTTONS) return;
    int btn = -1;
    if (type == IN_TOUCH && y >= ASK_BTN_Y0) btn = x < SCREEN_W / 2 ? 0 : 1;
    else if (type == IN_NEXT) { r_sel ^= 1; dirty = 1; cue(SFX_TAP); return; }
    else if (type == IN_SELECT) btn = r_sel;
    if (btn < 0) return;
    r_sel = (u8)btn;
    listen_result(btn == 0 ? ANS_TAP_YES : ANS_TAP_NO);
}

// Settings > GÜNLÜK RUTİN: the questions on/off, holiday mode, the week's stars.
void Game::routine_page_input(int type, int x, int y) {
    (void)x;
    if (set_page == PG_HABITS) {           // the table: any press goes back
        if (type == IN_TOUCH || type == IN_SELECT || type == IN_NEXT) { set_page = PG_ROUTINE; set_row = RT_HABITS; dirty = 1; cue(SFX_TAP); }
        return;
    }
    int row = set_row;
    if (type == IN_TOUCH) {
        if ((row = set_touch(y)) < 0) return;
        set_row = (u8)row;
    } else if (type == IN_NEXT) {
        set_row = (u8)((set_row + 1) % RT_ROWS);
        dirty = 1;
        return;
    } else if (type != IN_SELECT) {
        return;
    }
    switch (row) {
    case RT_ON:      s.opts ^= OPT_NO_ROUTINES; touched(K_ROUTINES); break;
    case RT_HOLIDAY: s.opts ^= OPT_HOLIDAY; touched(K_HOLIDAY); break;
    case RT_HABITS:  set_page = PG_HABITS; break;
    case RT_LOVE:    break;                // a count to read
    case RT_BACK:    set_page = PG_MAIN; set_row = SET_ROUTINE; break;
    }
    want_save = 1;
    dirty = 1;
    cue(SFX_TAP);
}

// What the radio should do (fw: net.cpp). The WiFi setup owns it while it runs; on USB power the link stays
// up (settings sync, journal, answers without a join); on battery for her question (the join
// starts while she is still asking) or a sync now and then (check_poll).
int Game::link() const {
    if (wifi_busy()) return LINK_OFF;
    if (plugged) return LINK_STAY;
    if (polling) return LINK_NOW;          // a battery sync (check_poll)
    if (scene == SC_ASK && r_stage <= RS_LISTEN) return LINK_NOW;
    return LINK_OFF;
}

// ---- settings sync with the parent page ------------------------------------------------------------
Settings Game::settings() const {
    Settings t;
    for (int k = 0; k < K_COUNT; k++) t.v[k] = 0;
    int nh = 0;
    for (int i = 0; i < HOL_MAX; i++) {
        t.hol[i][0] = t.hol[i][1] = 0;
        if (s.hol[i][0]) { t.hol[nh][0] = s.hol[i][0]; t.hol[nh][1] = s.hol[i][1]; nh++; }
    }
    t.v[K_ROUTINES] = !(s.opts & OPT_NO_ROUTINES);
    u32 on = ~s.q_off & Q_BUILTIN;
    t.v[K_QUESTIONS] = (u16)on;
    t.v[K_QUESTIONS2] = (u16)(on >> 16);
    t.v[K_WAKE_WEEKDAY] = (u16)clock_min(T_WAKE);
    t.v[K_WAKE_WEEKEND] = (u16)clock_min(T_WAKE_WE);
    t.v[K_BEDTIME] = (u16)clock_min(T_BED);
    t.v[K_HOLIDAY] = (s.opts & OPT_HOLIDAY) != 0;
    t.v[K_HOLIDAY_RANGES] = (u16)nh;
    t.v[K_LANG] = s.lang;
    t.v[K_VOLUME] = (u16)volume();
    t.v[K_BRIGHTNESS] = (u16)brightness();
    t.v[K_PLAY_MIN] = (u16)(play_limit_ms() / 60000);
    t.v[K_BREAK_MIN] = (u16)(break_ms() / 60000);
    t.v[K_CALM] = calm();
    t.v[K_SHAKE] = !(s.opts & OPT_NO_SHAKE);
    t.v[K_KID_BDAY] = s.kid_bday;
    t.v[K_BED_ON] = !(s.opts & OPT_NO_BEDTIME);
    t.v[K_LAMP] = (u16)(lamp_ms() / 60000);
    t.v[K_HATCH_DAY] = s.hatched ? s.hatch_day : 0;
    return t;
}

SyncMark Game::sync_mark() const {
    SyncMark m;
    m.dirty = cfg_dirty();
    for (int k = 0; k < K_COUNT; k++) m.gen[k] = cfg_gen[k];
    return m;
}

void Game::settings_synced(const SyncMark& sent) {   // the page has these: clear what was not edited since
    polling = poll_fails = 0;              // a battery sync is done: the link may go
    u32 was = cfg_dirty(), left = was;
    for (int k = 0; k < K_COUNT; k++)
        if ((sent.dirty >> k & 1) && cfg_gen[k] == sent.gen[k]) left &= ~(1u << k);
    set_cfg_dirty(left);
    if (left != was) want_save = 1;   // (on USB power a sync comes every minute: no save for nothing)
}

Settings merge_settings(const Settings& mine, u32 dirty, const Settings& page, u32 present) {
    static const u16 LO[K_COUNT] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 1};
    static const u16 HI[K_COUNT] = {1, 0xFFFF, 1439, 1439, 1439, 1, HOL_MAX, 0, LANG_COUNT - 1, VOL_OFF,
                                    255, 240, 240, 1, 1, (1 << (Q_C1 - 16)) - 1, 0xFFFF, 1, 30, 0xFFFF};
    Settings out = mine;
    for (int k = 0; k < K_COUNT; k++) {
        if (!(present >> k & 1) || (dirty >> k & 1) || page.v[k] < LO[k] || page.v[k] > HI[k]) continue;
        if (k == K_HOLIDAY_RANGES) {
            bool ok = true;
            for (int i = 0; i < page.v[k]; i++) ok &= page.hol[i][0] > 0 && page.hol[i][0] <= page.hol[i][1];
            if (!ok) continue;
            for (int i = 0; i < HOL_MAX; i++) {
                out.hol[i][0] = i < page.v[k] ? page.hol[i][0] : 0;
                out.hol[i][1] = i < page.v[k] ? page.hol[i][1] : 0;
            }
        }
        u16 b = page.v[k];
        if (k == K_KID_BDAY && b && kid_date(2000 + (b >> 9), b >> 5 & 15, b & 31) != b) continue;   // not a real day
        if (k == K_LAMP && b % 10) continue;
        if (k == K_HATCH_DAY && !mine.v[k]) continue;   // an egg has no birthday yet
        out.v[k] = page.v[k];
    }
    return out;
}

// A page config newer than (well, other than) the one the settings are based on: the toy's own changes
// since the last sync keep their value (the person holding the toy is right there).
void Game::apply_settings(u32 rev, const Settings& page, u32 present) {
    if (rev == s.cfg_rev) return;
    Settings m = merge_settings(settings(), cfg_dirty(), page, present);
    auto opt = [&](u8 bit, bool on) { s.opts = (u8)(on ? s.opts | bit : s.opts & ~bit); };
    opt(OPT_NO_ROUTINES, !m.v[K_ROUTINES]);
    s.q_off = ~((u32)m.v[K_QUESTIONS] | (u32)m.v[K_QUESTIONS2] << 16) & Q_BUILTIN;   // the parents' own: always on
    set_clock_min(T_WAKE, m.v[K_WAKE_WEEKDAY]);
    set_clock_min(T_WAKE_WE, m.v[K_WAKE_WEEKEND]);
    set_clock_min(T_BED, m.v[K_BEDTIME]);
    opt(OPT_HOLIDAY, m.v[K_HOLIDAY]);
    for (int i = 0; i < HOL_MAX; i++) { s.hol[i][0] = m.hol[i][0]; s.hol[i][1] = m.hol[i][1]; }
    s.lang = (u8)m.v[K_LANG];
    s.volume = (u8)m.v[K_VOLUME];
    s.muted = 0;
    s.bright = (u8)m.v[K_BRIGHTNESS];
    s.limit_min = (u8)m.v[K_PLAY_MIN];
    s.break_min = (u8)m.v[K_BREAK_MIN];
    opt(OPT_CALM, m.v[K_CALM]);
    opt(OPT_NO_SHAKE, !m.v[K_SHAKE]);
    s.kid_bday = m.v[K_KID_BDAY];
    opt(OPT_NO_BEDTIME, !m.v[K_BED_ON]);
    s.lamp = (u8)(m.v[K_LAMP] == 0 ? LAMP_OFF : m.v[K_LAMP] == 10 ? 0 : m.v[K_LAMP] / 10);
    if (s.hatched && m.v[K_HATCH_DAY] != s.hatch_day) set_hatch_day(m.v[K_HATCH_DAY]);
    routine_check();                       // switched off, muted, that question off or bedtime from the page
    s.cfg_rev = rev;
    want_save = 1;
    dirty = 1;
}

// The name pack's version of a line (Turkish only, the platform checks the language and the pack).
int name_line(int sfx, int line) {
    switch (line) {
    case V_AWAKE:   return NL_AWAKE;
    case V_MORNING: return NL_MORNING;
    case V_MISSED:  return NL_MISSED;
    case V_KID_BDAY: return NL_KID_BDAY;
    case V_HELLO:   return sfx == SFX_HELLO ? NL_BACK : NL_HELLO;   // back from her friends, or just hello
    default:        return -1;
    }
}

}  // namespace up
