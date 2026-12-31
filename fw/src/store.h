#pragma once
#include <stdint.h>
// The toy's private files: a microSD card (folder /unicorn/) wins, else the internal LittleFS partition
// (the "spiffs" one of default_16MB.csv), filled from fw/personal/ by `pio run -d fw -t uploadfs`.
//   voice_name.bin, routines_tr.bin   her lines with the child's name, the routine questions (tools/voice.py)
//   config.json                       {"listener": "host:port", "token": "..."} (server/API.md)
//   journal/                          open answers recorded while the listener was away (uploaded later)
// None of them has to exist: then she says her lines without a name and asks nothing.
enum { PACK_NAMES, PACK_ROUTINES, PACK_SONGS, PACKS };   // songs.bin: clip 0 the bayram song, 1 Midsommar
struct Pack { const uint8_t* data; uint32_t len; };
struct ListenerConf { char host[64]; uint16_t port; char token[80]; };
namespace up { struct Custom; }

// custom.bin, in the internal LittleFS only (the toy writes it): the parents' own routines from the family page,
// their table and clips (core custom_pack). A download replaces it whole: temporary file, read back, renamed.
bool store_custom_put(uint8_t* buf, uint32_t n);   // net task: buf (ps_malloc'd, checked) is taken over either way
uint32_t store_custom_gen();                       // bumps when a new one is in (main loop: apply its table)
bool store_custom(up::Custom* table, uint16_t* ver, Pack* clips);   // false: none (or still loading)

void store_begin();                       // setup(): mount the card and LittleFS, read config.json
void store_load_packs();                  // after the first frame: the packs into PSRAM, in a task
bool store_ready();                       // they are loaded (or absent): the memory left is anyone's
bool store_pack(int which, Pack* out);    // false: absent, damaged, or still loading
bool store_conf(ListenerConf* out);       // false: no config.json (no listener)
const char* store_where();                // "SD", "LittleFS" or "-" (serial log)

// A second copy of the save in the internal LittleFS (main loop only), outside the NVS partition that the
// Arduino core erases whole when it cannot initialise it, and that a lost key empties: written to a temporary
// file then renamed over the old one, so a power cut leaves the old copy or the new one, never half of one.
bool store_save_put(const uint8_t* p, uint32_t n);
uint32_t store_save_get(uint8_t* buf, uint32_t cap);   // 0: no copy
void store_save_remove();

// Journal (the net task only): at most JOURNAL_MAX_BYTES, nothing older than 7 days.
enum { JOURNAL_MAX_BYTES = 512 * 1024, JOURNAL_DAYS = 7 };
bool journal_add(const uint8_t* wav, uint32_t len, int question, uint32_t local_s);
// the oldest entry: its path, question index and local time; false when the journal is empty
bool journal_oldest(char* path, int n, int* question, uint32_t* local_s);
uint32_t journal_read(const char* path, uint8_t* buf, uint32_t cap);
void journal_remove(const char* path);
void journal_expire(uint32_t now_local_s);
