// Memory regions (docs/11, D49). At boot, after the frame buffer and before the radio starts, each
// owned region is carved out of the heap in one piece and never returned: whatever the heap does
// later (Wi-Fi, TLS, the card), these are there. A BLOCK region is one buffer for one user; an
// ARENA region is a small heap of its own (TLSF) for a user that allocates and frees. The reserved
// regions are budgets for memory that libraries take from the heap themselves (Wi-Fi and lwIP, the
// card driver): their owners report what they use.
#pragma once
#include <stdint.h>

#include "arena.h"

namespace fy::mem {

enum Id : uint8_t { REC, TLS, TURN, WORK, READ, NET, STORAGE, COUNT };

// the recording's ring: 6 chunks of 128 ms (nb/rec.cpp), so a card busy for ~0.4 s loses nothing
constexpr uint32_t REC_BYTES = 24 * 1024u;
// every allocation of a TLS connection: the handshake and the two record buffers (16.7 + 4.4 KB).
// Measured 17.5 KB at the peak (12-13, DeepSeek and DashScope, one connection at a time; was 40 KB,
// D60); what does not fit goes to the heap and is counted (MEM tls heap_fallbacks)
constexpr uint32_t TLS_BYTES = 24 * 1024u;
// the feiyu task's turn (core/agent Mem, 6 KB; the rest keeps her reasoning's start). Tool results,
// a write's content and an edit's texts go to the card (D68). Carved at boot (D60: taken from the
// heap while she answered, D59, it was not always there in one piece)
constexpr uint32_t TURN_BYTES = 8 * 1024u;
// the notebook's inbox work (nb/worker.cpp): the model's reply 12, the notebook's scratch 1.5, where
// the latest notes are in the index 0.6, the items 1.7. The words stay on the card and are read in
// pieces as they are sent and logged (D60). Not shared with the turn: she organises an entry inside
// her turn (nb note). Carved at boot (D60: was taken from the heap while used, D59)
// 15.8 KB on the device; the 64-bit desktop's pointers make the items 1.1 KB larger
constexpr uint32_t WORK_BYTES = sizeof(void *) == 4 ? 16 * 1024u : 17 * 1024u;
// the reading pages' text (nb/pages.cpp): a window of the file, whole lines, about 2 KB, and who links
// to it; then where the windows before it start (D60: was the whole file, cut at 6 KB)
constexpr uint32_t READ_TEXT = 2368, READ_STARTS = 48;
constexpr uint32_t READ_BYTES = READ_TEXT + READ_STARTS * 4;   // 2.5 KB
// reserve: radio 46.4 + association 11.6 + lwIP data in flight 6.4 + slack 4.8 (D40)
constexpr uint32_t NET_BYTES = 69 * 1024u;
// reserve: the card driver mounted with STORAGE_FILES slots, measured 17840 bytes on the device
// (both slots' 4 KB sector caches, allocated at mount); check's parsers and the listings take the
// rest, 22 KB at their peak
constexpr int STORAGE_FILES = 2;
constexpr uint32_t STORAGE_BYTES = 24 * 1024u;

enum Kind : uint8_t { BLOCK, ARENA, RESERVE };

struct Region {
    const char *name;
    uint32_t size;
    Kind kind;
    uint32_t used, peak;
};

bool begin();                    // carve the owned regions; false if one did not fit
bool ready();
Region region(Id id);            // a snapshot, used/peak current
void *block(Id id);              // a BLOCK region's buffer (nullptr if it did not fit)
Arena &arena(Id id);             // an ARENA region's heap
// An ARENA region lent to the heap and taken back (D56): the phone setup's hotspot needs more than
// the heap has once Wi-Fi is up, while TLS is idle (no connection open: hal::tlsRegion(false) first).
// reclaim takes it back in up to Arena::MAX_POOLS pieces, the largest first (the first at least
// RECLAIM_FIRST: a TLS record buffer and the allocator's table); false: not enough room, still lent
constexpr uint32_t RECLAIM_FIRST = 18 * 1024u, RECLAIM_PIECE = 512;
bool lend(Id id);                // false: not an arena, not carved, or something is allocated in it
bool reclaim(Id id);
bool lent(Id id);
// an arena region there to use: carved, and not lent (D60: every region is carved at boot; only the
// phone setup lends TLS for a while, D56)
bool has(Id id);
void report(Id id, uint32_t used);   // a reserve's or a block's owner tells what it holds now

enum Stage : uint8_t { BOOT_HAL, BOOT_REGIONS, BOOT_TASKS, BOOT_STAGES };
void noteBoot(Stage s);   // free heap at the boot stages, for the "MEM boot" line

// "MEM <name> size=.. used=.. peak=.. kind=block|arena|reserve" lines, then heap, TLS and task stacks
using LineFn = void (*)(const char *line);
void dump(LineFn out);
using LineCtxFn = void (*)(const char *line, void *ctx);
void dump(LineCtxFn out, void *ctx);

}  // namespace fy::mem
