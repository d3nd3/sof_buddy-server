#include "lag_compensation_logic.h"

#include <cstdio>
#include <cstdlib>

using namespace lagcomp;

static int g_bad = 0;
#define CHECK(x)                                              \
    do {                                                      \
        if (!(x)) {                                           \
            std::printf("FAILED line %d: %s\n", __LINE__, #x); \
            ++g_bad;                                          \
        }                                                     \
    } while (0)

static double Rand01() { return std::rand() / (RAND_MAX + 1.0); }
static bool Close(double a, double b, double e) { return std::fabs(a - b) <= e; }

static Place At(float x, float y, float yaw = 0) {
    Place p;
    p.origin[0] = x;
    p.origin[1] = y;
    p.angles[1] = yaw;
    for (int k = 0; k < 2; ++k) {
        p.mins[k] = -16;
        p.maxs[k] = 16;
    }
    p.mins[2] = -24;
    p.maxs[2] = 32;
    return p;
}

// A runner at 300 units a second, known exactly at every moment. The shooter's
// game is played out step by step, without SeenTime: a picture leaves at T,
// arrives half a ping later and is glided to during the 100 ms after that.
static void Runner() {
    int hit = 0, beside = 0, without = 0, capped = 0;
    const int n = 10000;
    const double pings[4] = {0, 35, 110, 250};
    for (int i = 0; i < n; ++i) {
        const double ping = pings[i % 4];
        const double v = 0.3;  // units in a millisecond
        History h;
        for (int k = 0; k <= 9; ++k)
            h.Push(1000 + k * 100, At(static_cast<float>(v * k * 100), 0), true);
        const double now = 2000;                 // the picture that works out the shot
        const double arrival = now - 100 * Rand01();
        const double pressed = arrival - ping / 2;      // on his own clock
        // Newest picture that had reached him, and how far he had glided to it.
        double newest = std::floor((pressed - ping / 2) / 100) * 100;
        const double glide = (pressed - (newest + ping / 2)) / 100;
        const double sawX = v * (newest - 100 + 100 * glide - 1000);

        Commands c;
        c.Note(arrival, true, 0, 0);
        const double t = SeenTime(now, c.TakeAim(now - 100), ping, 250);
        Place out;
        CHECK(h.At(t, At(static_cast<float>(v * 1000), 0), &out));
        const double off = std::fabs(out.origin[0] - sawX);
        const bool overLimit = now - (arrival - ping - 100) > 250;
        if (overLimit) {
            ++capped;
            // Then he is put exactly 250 ms back, no further.
            CHECK(Close(out.origin[0], v * (now - 250 - 1000), 0.01));
            continue;
        }
        CHECK(off < 0.01);
        hit += off < 16;
        beside += std::fabs(out.origin[0] - (sawX + 30)) < 16;
        without += std::fabs(v * 1000 - sawX) < 16;
    }
    std::printf("runner: %d shots, %d within the limit: hit %d, 30 beside hit %d, "
                "without the feature %d hit\n", n, n - capped, hit, beside, without);
    CHECK(hit == n - capped && beside == 0 && without == 0);
}

static void Breaks() {
    History h;
    Place out;
    CHECK(!h.At(1000, At(0, 0), &out));
    for (int k = 0; k < 7; ++k)
        h.Push(1000 + 100 * k, At(k * 30.0f, 0), true);
    CHECK(h.Count() == kPictures);
    CHECK(h.At(1250, At(190, 0), &out) && Close(out.origin[0], 75, 0.01));
    CHECK(!h.At(1199, At(190, 0), &out));            // before the oldest picture
    CHECK(h.At(5000, At(190, 0), &out) && out.origin[0] == 180);  // never past the newest
    CHECK(!h.At(1550, At(400, 0), &out));            // has jumped since the last picture
    h.Push(1700, At(400, 0), true);                  // a jump to another place
    CHECK(h.Count() == 1);
    CHECK(!h.At(1650, At(400, 0), &out));
    CHECK(h.At(1700, At(410, 0), &out) && out.origin[0] == 400);
    h.Push(1800, At(410, 0), false);                 // dead
    CHECK(h.Count() == 0);
    h.Push(1900, At(415, 0), true);                  // a new life
    CHECK(!h.At(1850, At(415, 0), &out));
    h.Push(1900, At(415, 0), true);                  // a clock that stands still
    CHECK(h.Count() == 1);
}

static void Boxes() {
    History h;
    Place stand = At(0, 0, 350), crouch = At(20, 0, 10), out;
    crouch.maxs[2] = 8;
    h.Push(100, stand, true);
    h.Push(200, crouch, true);
    CHECK(h.At(140, crouch, &out) && out.maxs[2] == 32);
    CHECK(h.At(160, crouch, &out) && out.maxs[2] == 8);
    CHECK(h.At(150, crouch, &out) && Close(std::remainder(out.angles[1], 360.0f), 0, 0.001));
}

static void Aim() {
    Commands c;
    c.Note(10, false, 0, 100);
    c.Note(20, true, 0, 100);
    c.Note(60, true, 0, 150);
    CHECK(c.TakeAim(5) == 20);   // still crosshair: the press
    CHECK(c.TakeAim(5) == 60);   // held: the newest
    c.Note(70, false, 0, 150);
    c.Note(120, true, 0, 150);
    c.Note(180, true, 0, 2000);
    CHECK(c.TakeAim(105) == 180);  // turned after the press: the newest
    c.Note(190, false, 0, 32760);
    c.Note(210, true, 0, 32760);
    c.Note(220, true, 0, -32760);
    CHECK(c.TakeAim(205) == 210);  // over the seam of the angles
    c.Note(230, false, 0, 0);
    c.Note(240, true, 0, 0);
    c.Note(330, true, 0, 0);
    CHECK(c.TakeAim(305) == 330);  // an old press (gun was not ready)
    CHECK(SeenTime(1000, 950, 35, 250) == 815);
    CHECK(SeenTime(1000, 950, 250, 250) == 750);
    CHECK(SeenTime(1000, 0, 0, 250) == 900);
    CHECK(SeenTime(1000, 5000, -3, 250) == 900);
}

static void Ping() {
    int r[16];
    for (int& v : r)
        v = 40;
    CHECK(SteadyPing(r, 16, 40) == 40);
    r[5] = 440;  // one bad packet: the engine says 65
    CHECK(SteadyPing(r, 16, 65) == 40);
    CHECK(SteadyPing(r, 16, 300) == 300);  // the ring is something else
    int none[16] = {};
    CHECK(SteadyPing(none, 16, 70) == 70);
    CHECK(SteadyPing(none, 16, -1) == 0);
}

static void Turns() {
    for (int i = 0; i < 2000; ++i) {
        Place a = At(static_cast<float>(Rand01() * 4000), 5, static_cast<float>(Rand01() * 360));
        Place b = At(static_cast<float>(Rand01() * 4000), 9, static_cast<float>(Rand01() * 360));
        a.angles[0] = static_cast<float>(Rand01() * 40 - 20);
        b.angles[2] = static_cast<float>(Rand01() * 40 - 20);
        float p[3] = {a.origin[0] + 7, -3, 20}, q[3], back[3];
        MovePoint(a, b, p, q);
        CHECK(Close(Distance(a.origin, p), Distance(b.origin, q), 0.01));
        MovePoint(b, a, q, back);
        CHECK(Distance(p, back) < 0.01f);
    }
    // 90 degrees to the left: in front stays in front.
    Place a = At(0, 0, 0), b = At(100, 0, 90);
    float front[3] = {10, 0, 0}, q[3];
    MovePoint(a, b, front, q);
    CHECK(Close(q[0], 100, 0.001) && Close(q[1], 10, 0.001));
    // Did not turn: the direction keeps every bit.
    float d[3] = {0.1f, 0.2f, 0.3f}, e[3];
    b.angles[1] = 0;
    TurnVector(a, b, d, e);
    CHECK(std::memcmp(d, e, sizeof(d)) == 0);
}

static void Bits() {
    unsigned char before[416], moved[416], cur[416];
    for (int i = 0; i < 416; ++i) {
        before[i] = static_cast<unsigned char>(std::rand());
        moved[i] = static_cast<unsigned char>(std::rand());
    }
    std::memcpy(cur, moved, sizeof(cur));
    CHECK(RestoreWords(cur, before, moved, 416) == 0);
    CHECK(std::memcmp(cur, before, 416) == 0);
    std::memcpy(cur, moved, sizeof(cur));
    cur[41] ^= 1;  // somebody else wrote word 10 in between: that stays
    CHECK(RestoreWords(cur, before, moved, 416) == 1);
    CHECK(std::memcmp(cur + 40, before + 40, 4) != 0);
    CHECK(std::memcmp(cur, before, 40) == 0 && std::memcmp(cur + 44, before + 44, 372) == 0);

    Link head{&head, &head}, n[4];
    Link* last = &head;
    for (Link& x : n) {
        x = {last, &head};
        last->next = &x;
        head.prev = &x;
        last = &x;
    }
    Link* p = n[1].prev;
    Link* q = n[1].next;
    p->next = q;
    q->prev = p;
    CHECK(Relink(&n[1], p, q));
    int i = 0;
    for (Link* x = head.next; x != &head; x = x->next, ++i)
        CHECK(x == &n[i]);
    CHECK(i == 4);
    Link lone{nullptr, nullptr};
    CHECK(!Relink(&lone, &n[0], &n[2]));
    CHECK(!Relink(&lone, nullptr, nullptr));
}

int main() {
    std::srand(7);
    Runner();
    Breaks();
    Boxes();
    Aim();
    Ping();
    Turns();
    Bits();
    CHECK(HitsAtOnce(11) && !HitsAtOnce(2) && !HitsAtOnce(9) && !HitsAtOnce(14) && !HitsAtOnce(0) && HitsAtOnce(16) && HitsAtOnce(17) && !HitsAtOnce(18));
    std::printf(g_bad ? "%d checks FAILED\n" : "all checks passed\n", g_bad);
    return g_bad ? 1 : 0;
}
