#include "rec.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>

#include "../core/ui/i18n.h"
#include "../core/clock/clock.h"
#include "../core/console/console.h"
#include "../core/hal/hal.h"
#include "../core/fs/log.h"
#include "../core/hal/os.h"
#include "../core/mem/mem.h"
#include "../core/task/tasks.h"
#include "inbox.h"
#include "worker.h"

namespace fy::nb::rec {

namespace {

constexpr uint32_t RATE = 16000;
// the recording region is a ring of chunks the microphone fills while the card is written (docs/11):
// a write to the card costs ~120 ms whatever its size (the file opened, found and closed), and one
// chunk is 128 ms, so the writes take what is filled, up to BATCH chunks at a time, and a card busy
// with something else for up to RING - BATCH chunks loses nothing (12-10: two halves lost 1.2 s)
constexpr int CHUNK = 2048;    // samples in a chunk: 128 ms, 4 KB
constexpr int RING = (int)(mem::REC_BYTES / (CHUNK * sizeof(int16_t)));
constexpr int BATCH = 3;
static_assert(RING >= BATCH + 2 && RING <= hal::MIC_QUEUE, "the ring: a batch written while the rest fills");
constexpr int WARMUP = 1024;   // the first 64 ms are dropped as well
constexpr int FADE = 64;       // the first samples kept fade in (no click)

int16_t *buf = nullptr;        // RING x CHUNK: the recording region (mem::REC)
static_assert(WARMUP <= CHUNK, "the warm-up fits in the ring's last chunk");
os::Signal go;
std::atomic<bool> busy{false}, held{false}, isLive{false};
std::atomic<uint32_t> recMs{0}, perPiece{120000};
std::atomic<int> pieceNo{0};
// chunks handed to the microphone (the recording task's count, for the screen): what is filled of
// them is what is heard, whether or not the card has taken it yet (D70)
std::atomic<uint32_t> handed{0};
std::atomic<uint32_t> liveAt{0};   // when sound began (the clock caps what is shown: the desktop fills at once)
std::atomic<uint32_t> downAt{0}, upAt{0};   // the talk key: a tap is told by the clock (the first half is 128 ms of samples, more on the desktop)
char noteText[64] = "";
std::atomic<uint32_t> noteMs{0};

void setNote(const char *s) {
    snprintf(noteText, sizeof noteText, "%s", s);
    noteMs = hal::ms() | 1;
}

constexpr int16_t MARK = 0x7FF7;   // a sample the microphone's warm-up all but never leaves
bool heard(const volatile int16_t *last, uint32_t ms) {
    uint32_t t0 = hal::ms();
    while (last[0] == MARK && last[-1] == MARK)
        if (hal::ms() - t0 > ms) return false;
        else os::sleepMs(2);
    return true;
}

// chunks filled and not written: of the `out` queued, the microphone has not finished micBusy()
int waitFilled(int out, uint32_t ms) {
    uint32_t t0 = hal::ms();
    for (;;) {
        int n = out - hal::micBusy();
        if (n > 0) return n;
        if (hal::ms() - t0 > ms) return 0;
        os::sleepMs(2);
    }
}
int16_t *chunk(uint32_t i) { return buf + (i % RING) * CHUNK; }

void say(const char *f, int a, int b, uint32_t c) {
    char l[96];
    snprintf(l, sizeof l, f, a, b, (unsigned)c);
    consoleWrite(l);
}

// the recording task: one recording per start()
void run(void *) {
    tasks::storageFirst();   // its card writes go ahead of the pages' (D48)
    for (;;) {
        go.take(os::FOREVER);
        const uint32_t tGo = hal::ms();
        char p[48], why[96] = "";
        // the microphone first: the inbox entry is written while it settles and fills (D48: the entry
        // first took 0.2-1.6 s before a sample was heard)
        bool ok = hal::micBegin(RATE);
        if (!ok) snprintf(why, sizeof why, "the microphone did not start");
        // the warm-up is in when its last two samples are no longer the mark: the microphone gives sound
        // the warm-up in the ring's last chunk: it is handed to the microphone only once the warm-up is
        // in (D60: was a static 2 KB of its own); the rest of the ring right behind it, no gap
        int16_t *warm = chunk(RING - 1);
        for (int i = 0; i < WARMUP; ++i) warm[i] = MARK;
        uint32_t queued = 0, written = 0;   // chunks handed to the microphone / written to the card
        handed = 0;
        if (ok && !hal::micQueue(warm, WARMUP)) ok = false;
        for (; ok && queued < (uint32_t)RING - 1; ++queued) hal::micQueue(chunk(queued), CHUNK);
        if (ok && !heard(warm + WARMUP - 1, 1000)) ok = false, snprintf(why, sizeof why, "the microphone gave nothing");
        const uint32_t tMic = hal::ms();
        if (ok) hal::micQueue(chunk(queued), CHUNK), ++queued;
        handed = queued, liveAt = hal::ms();
        if (ok) isLive = true;
        inbox::Entry e;
        e.seq = inbox::newSeq();
        e.src = 'v', e.state = inbox::REC;
        e.at = clock::now(), e.up = hal::ms(), e.boot = inbox::bootNo();
        if (!inbox::save(e)) {
            if (ok) snprintf(why, sizeof why, "could not write the inbox entry");
            ok = false;
        }
        {   // how long from the key to sound, and the entry written meanwhile (docs/11)
            char l[96];
            snprintf(l, sizeof l, "NB rec start seq=%d mic=%ums save=%ums", e.seq, (unsigned)(tMic - tGo), (unsigned)(hal::ms() - tMic));
            consoleWrite(l);
        }
        uint32_t samples = 0, inPiece = 0, t0 = hal::ms(), maxWrite = 0;
        int k = 0, maxBatch = 0, dry = 0;   // dry: times the microphone had no buffer left (sound lost, D70)
        bool full = false;
        const uint32_t pieceSamples = perPiece.load() * (RATE / 1000);
        while (ok) {
            int n = waitFilled((int)(queued - written), 1000);
            if (!n) {
                ok = false, snprintf(why, sizeof why, "the microphone gave nothing for 1 s");
                break;
            }
            const bool last = !held;   // released: what is filled now is the end
            if (inPiece >= pieceSamples) {   // the next piece
                if (k + 1 >= inbox::MAX_SEGS) {
                    full = true;
                    break;
                }
                ++k, inPiece = 0, pieceNo = k;
            }
            // contiguous in the ring, at most BATCH, and not past the piece's end
            const int idx = (int)(written % RING);
            if (n > RING - idx) n = RING - idx;
            if (n > BATCH) n = BATCH;
            const int toEnd = (int)((pieceSamples - inPiece + CHUNK - 1) / CHUNK);
            if (n > toEnd) n = toEnd;
            int16_t *h = chunk(written);
            if (!samples)
                for (int i = 0; i < FADE; ++i) h[i] = (int16_t)((int32_t)h[i] * i / FADE);
            inbox::segPath(e.seq, k, "pcm", p, sizeof p);
            const uint32_t tw = hal::ms();
            const bool wrote = fs::append(sysId(), p, reinterpret_cast<const char *>(h), (size_t)n * CHUNK * sizeof(int16_t)).ok();
            if (hal::ms() - tw > maxWrite) maxWrite = hal::ms() - tw;
            if (n > maxBatch) maxBatch = n;
            if (!wrote) {
                ok = false, snprintf(why, sizeof why, "could not write %s", p);
                break;
            }
            samples += (uint32_t)n * CHUNK, inPiece += (uint32_t)n * CHUNK, written += (uint32_t)n;
            recMs = samples * 1000 / RATE;
            if (last) break;
            // never ahead of the clock (the desktop's microphone has no pace of its own)
            while (samples * 1000 / RATE > hal::ms() - t0 + 300) os::sleepMs(5);
            if (queued < written + RING && hal::micBusy() == 0) ++dry;   // all it had was filled before this: a gap
            for (; queued < written + RING; ++queued) hal::micQueue(chunk(queued), CHUNK);
            handed = queued;
        }
        hal::micEnd();
        if (samples) {   // also kept in the log: how the card kept up (D70)
            char l[112];
            snprintf(l, sizeof l, "NB rec writes max=%ums batch=%d held=%u dry=%d", (unsigned)maxWrite, maxBatch, (unsigned)heldMs(), dry);
            consoleWrite(l);
            logs::put(dry ? logs::ERR : logs::OUT, "%s", l);
        }
        isLive = false;
        e.ms = samples * 1000 / RATE;
        e.segs = samples ? k + 1 : 0;
        if (!ok) {
            say("NB rec failed seq=%d pieces=%d ms=%u", e.seq, e.segs, e.ms);
            consoleWrite(why);
            setNote(tr("录音失败", "Recording failed"));
        }
        if (heldMs() < MIN_MS) {   // a tap: not speech, nothing to say about it (D69)
            inbox::remove(e.seq);
            say("NB rec dropped seq=%d pieces=%d ms=%u", e.seq, e.segs, e.ms);
        } else if (ok && (e.ms < SPEECH_MS || heldMs() < SPEECH_MS)) {   // let go before a word could be said (D72)
            inbox::remove(e.seq);
            setNote(tr("太短了：按住再说", "Too short: hold, then talk"));
            say("NB rec short seq=%d pieces=%d ms=%u", e.seq, e.segs, e.ms);
        } else {
            e.state = inbox::ASR;
            if (!inbox::save(e)) setNote(tr("录音失败：写不进收件箱", "Recording failed: inbox not written"));
            if (full) setNote(tr("录到 10 分钟上限，后面的没录到", "10 minutes at most: the rest was not recorded"));
            say("NB rec done seq=%d pieces=%d ms=%u", e.seq, e.segs, e.ms);
            worker::kick();
        }
        busy = false;
        worker::changed();
    }
}

}  // namespace

void begin() {
    // the recording region, carved at boot (docs/11): there whatever the heap does later
    
    buf = static_cast<int16_t *>(mem::block(mem::REC));
    if (buf) mem::report(mem::REC, RING * CHUNK * sizeof(int16_t));
    // core 1, away from Wi-Fi and the feiyu task (D48): the microphone's interrupt and task go with it
    if (!buf || os::spawn({"nbrec", run, nullptr, 5 * 1024, 1, 2})   /* peak 2.2 KB (D60) */ < 0) consoleWrite("ERR nb: no recording task");
}

bool start() {
    bool expected = false;
    if (!buf || !busy.compare_exchange_strong(expected, true)) return false;
    held = true, recMs = 0, pieceNo = 0, noteText[0] = 0;
    downAt = hal::ms(), upAt = 0;
    go.give();
    return true;
}

void setHeld(bool h) {
    if (held && !h && busy && !upAt) upAt = hal::ms() | 1;
    held = h;
}
uint32_t heldMs() { return (upAt ? upAt.load() : hal::ms()) - downAt; }
bool recording() { return busy; }
bool live() { return isLive; }
// chunks the microphone has filled: handed, less those it is still filling
uint32_t filled() {
    uint32_t h = handed.load();
    int busy = hal::micBusy();
    return busy > 0 && (uint32_t)busy <= h ? h - (uint32_t)busy : h;
}
// while it records: what is heard so far, from the microphone (D70: it was what the card had taken,
// and a card busy with her work made the seconds jump); after: what was kept
uint32_t ms() {
    if (!isLive) return recMs;
    // the clock, up to the end of the chunk being filled: smooth while it hears, still when it ran dry
    uint32_t heard = (filled() + 1) * CHUNK * 1000 / RATE;
    uint32_t clockMs = hal::ms() - liveAt.load();
    if (heard > clockMs) heard = clockMs;
    return heard > recMs ? heard : recMs.load();
}
// the newest filled chunk's loudness, 0-5 (read on the front task, as the microphone goes on)
int level() {
    uint32_t f = filled();
    if (!isLive || !f) return 0;
    const int16_t *h = chunk(f - 1);
    int pk = 0;
    for (int i = 0; i < CHUNK; i += 4) pk = abs(h[i]) > pk ? abs(h[i]) : pk;
    return pk < 400 ? 0 : (int)fminf(5, log2f(pk / 400.0f) + 1);
}
int piece() { return pieceNo; }
const char *note() { return noteText; }
uint32_t noteAt() { return noteMs; }
void setPieceMs(uint32_t v) { perPiece = v < 1000 ? 1000 : v; }
uint32_t pieceMs() { return perPiece; }

bool typed(const char *text, int &seq, char *why, int cap) {
    inbox::Entry e;
    e.seq = seq = inbox::newSeq();
    e.src = 'k', e.state = inbox::ASR, e.at = clock::now(), e.up = hal::ms(), e.boot = inbox::bootNo();
    char p[48];
    inbox::path(e.seq, "text", p, sizeof p);
    if (!text[0]) return snprintf(why, cap, "没有字"), false;
    if (!fs::write(sysId(), p, text, strlen(text)).ok() || !inbox::save(e)) return inbox::remove(e.seq), snprintf(why, cap, "写不进收件箱"), false;
    say("NB typed seq=%d pieces=%d ms=%u", e.seq, 0, 0);
    worker::kick();
    worker::changed();
    return true;
}

bool inject(const char *files, int &seq, char *why, int cap) {
    inbox::Entry e;
    e.seq = seq = inbox::newSeq();
    e.src = 'v', e.state = inbox::REC, e.at = clock::now(), e.up = hal::ms(), e.boot = inbox::bootNo();
    if (!inbox::save(e)) return snprintf(why, cap, "could not write the inbox entry"), false;
    char chunk[1024], name[96], p[48];
    uint32_t samples = 0, inPiece = 0, limit = perPiece.load() * (RATE / 1000);
    int k = 0;
    for (const char *s = files; *s;) {
        while (*s == ' ') ++s;
        int n = (int)strcspn(s, " ");
        if (!n) break;
        snprintf(name, sizeof name, "%.*s", n, s);
        s += n;
        // a WAV: find its "data" chunk (after "fmt "), check the format
        fs::Result r;
        uint8_t h[12];
        if (fs::readAt(sysId(), name, 0, reinterpret_cast<char *>(h), 12, r) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
            return inbox::remove(e.seq), snprintf(why, cap, "%s: not a WAV file", name), false;
        uint32_t at = 12, dataAt = 0, dataLen = 0;
        while (!dataAt) {
            uint8_t c[8];
            if (fs::readAt(sysId(), name, at, reinterpret_cast<char *>(c), 8, r) != 8) break;
            uint32_t len = c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24;
            if (!memcmp(c, "fmt ", 4)) {
                uint8_t f[16];
                fs::readAt(sysId(), name, at + 8, reinterpret_cast<char *>(f), 16, r);
                uint32_t rate = f[4] | f[5] << 8 | f[6] << 16 | (uint32_t)f[7] << 24;
                if (f[0] != 1 || f[2] != 1 || rate != RATE || f[14] != 16)
                    return inbox::remove(e.seq), snprintf(why, cap, "%s: not 16 kHz mono 16-bit PCM", name), false;
            } else if (!memcmp(c, "data", 4))
                dataAt = at + 8, dataLen = len;
            at += 8 + len + (len & 1);
        }
        if (!dataAt) return inbox::remove(e.seq), snprintf(why, cap, "%s: no audio", name), false;
        for (uint32_t off = 0; off + 1 < dataLen;) {
            if (inPiece >= limit && k + 1 < inbox::MAX_SEGS) ++k, inPiece = 0;
            uint32_t room = limit > inPiece ? (limit - inPiece) * 2 : sizeof chunk;
            int want = (int)(dataLen - off < sizeof chunk ? dataLen - off : sizeof chunk);
            if ((uint32_t)want > room) want = (int)room;
            want &= ~1;
            int got = fs::readAt(sysId(), name, dataAt + off, chunk, want, r);
            if (got <= 0) return inbox::remove(e.seq), snprintf(why, cap, "%s: read failed", name), false;
            inbox::segPath(e.seq, k, "pcm", p, sizeof p);
            if (!fs::append(sysId(), p, chunk, (size_t)got).ok()) return inbox::remove(e.seq), snprintf(why, cap, "could not write %s", p), false;
            off += (uint32_t)got, samples += (uint32_t)got / 2, inPiece += (uint32_t)got / 2;
        }
    }
    e.segs = samples ? k + 1 : 0;
    e.ms = (uint32_t)((uint64_t)samples * 1000 / RATE);   // 9 minutes' samples × 1000 is past 32 bits
    if (!samples) return inbox::remove(e.seq), snprintf(why, cap, "no audio in %s", files), false;
    e.state = inbox::ASR;
    if (!inbox::save(e)) return snprintf(why, cap, "could not write the inbox entry"), false;
    say("NB rec done seq=%d pieces=%d ms=%u", e.seq, e.segs, e.ms);
    worker::kick();
    worker::changed();
    return true;
}

}  // namespace fy::nb::rec
