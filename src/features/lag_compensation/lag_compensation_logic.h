#pragma once

// The arithmetic of lag_compensation, without engine, game or Windows, so that
// tools/tests/lag_compensation can run it on any computer. All times are
// milliseconds of one steady clock of the server.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lagcomp {

constexpr int kPictures = 5;           // pictures kept for each player
constexpr float kJumpUnits = 100.0f;   // further than this in one picture = not walked
constexpr double kPictureMs = 100.0;   // the player's game glides between two pictures
constexpr int kStillAngle = 182;       // 1 degree in the 16 bit angles of a command

/** Where one body stood when a picture was made. */
struct Place {
    float origin[3] = {0, 0, 0};
    float angles[3] = {0, 0, 0};
    float mins[3] = {0, 0, 0};
    float maxs[3] = {0, 0, 0};
};

inline float Distance(const float* a, const float* b) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}

inline float LerpAngle(float a, float b, float f) {
    const float d = std::remainder(b - a, 360.0f);
    return a + d * f;
}

/** The last pictures of one player. Holds only pictures of one unbroken life:
 *  a death, a spawn or a jump empties it, so nothing older can ever be used. */
class History {
public:
    void Clear() { count_ = 0; }
    int Count() const { return count_; }

    void Push(double timeMs, const Place& place, bool alive) {
        if (!alive) {
            Clear();
            return;
        }
        if (count_ > 0 && (timeMs <= Newest().time ||
                           Distance(Newest().place.origin, place.origin) > kJumpUnits))
            Clear();
        if (count_ == kPictures) {
            for (int i = 1; i < kPictures; ++i)
                pics_[i - 1] = pics_[i];
            --count_;
        }
        pics_[count_].time = timeMs;
        pics_[count_].place = place;
        ++count_;
    }

    /** The place at a time. False = stay where you are now: no pictures, the
     *  time lies before his spawn or jump, or he has just jumped. */
    bool At(double timeMs, const Place& now, Place* out) const {
        if (count_ == 0 || Distance(Newest().place.origin, now.origin) > kJumpUnits)
            return false;
        if (timeMs < pics_[0].time)
            return false;
        // His game never shows more than the newest picture.
        if (timeMs >= Newest().time) {
            *out = Newest().place;
            return true;
        }
        int i = count_ - 1;
        while (i > 0 && pics_[i - 1].time > timeMs)
            --i;
        const Picture& a = pics_[i - 1];
        const Picture& b = pics_[i];
        const float f = static_cast<float>((timeMs - a.time) / (b.time - a.time));
        for (int k = 0; k < 3; ++k) {
            out->origin[k] = a.place.origin[k] + (b.place.origin[k] - a.place.origin[k]) * f;
            out->angles[k] = LerpAngle(a.place.angles[k], b.place.angles[k], f);
        }
        // Standing or crouched does not glide: take the nearer picture.
        const Place& box = f < 0.5f ? a.place : b.place;
        std::memcpy(out->mins, box.mins, sizeof(out->mins));
        std::memcpy(out->maxs, box.maxs, sizeof(out->maxs));
        return true;
    }

private:
    struct Picture {
        double time = 0;
        Place place;
    };
    const Picture& Newest() const { return pics_[count_ - 1]; }

    Picture pics_[kPictures];
    int count_ = 0;
};

// ---------------------------------------------------------------------------
// Which moment did the shooter see?
// ---------------------------------------------------------------------------

/** What is known of a shooter's commands. */
struct Commands {
    double last = 0;          // arrival of his newest command
    std::int16_t angles[2] = {0, 0};
    double press = 0;         // arrival of the command that pressed the trigger, 0 = none
    std::int16_t pressAngles[2] = {0, 0};
    bool held = false;

    void Note(double timeMs, bool attack, std::int16_t pitch, std::int16_t yaw) {
        last = timeMs;
        angles[0] = pitch;
        angles[1] = yaw;
        if (attack && !held) {
            press = timeMs;
            pressAngles[0] = pitch;
            pressAngles[1] = yaw;
        }
        held = attack;
    }

    /** Arrival of the command that the aim of this shot belongs to. The game
     *  shoots with the NEXT picture and with the newest view angles. So the
     *  newest command counts. Only when he pressed after the last picture and
     *  did not turn since, he waited with a still crosshair: then the press. */
    double TakeAim(double lastPictureMs) {
        const double pressed = press;
        press = 0;
        if (pressed > lastPictureMs && Near(pressAngles[0], angles[0]) &&
            Near(pressAngles[1], angles[1]))
            return pressed;
        return last;
    }

private:
    static bool Near(std::int16_t a, std::int16_t b) {
        const int d = static_cast<std::int16_t>(static_cast<std::uint16_t>(a) -
                                                static_cast<std::uint16_t>(b));
        return d <= kStillAngle && d >= -kStillAngle;
    }
};

/** The time of the picture on his screen at that command, never more than
 *  limitMs before now. */
inline double SeenTime(double nowMs, double aimMs, double pingMs, double limitMs) {
    if (!(aimMs > 0) || aimMs > nowMs)
        aimMs = nowMs;
    if (!(pingMs > 0))
        pingMs = 0;
    const double seen = aimMs - pingMs - kPictureMs;
    const double oldest = nowMs - limitMs;
    return seen < oldest ? oldest : seen;
}

/** Ping from the engine's ring of single measurements: the mean without the
 *  highest and the lowest, so that one bad packet does not count. The ring is
 *  only believed when its plain mean fits the engine's own average. */
inline double SteadyPing(const int* ring, int n, int average) {
    if (average < 0 || average > 9999)
        average = 0;
    int used = 0, high = -1, low = 100000;
    double sum = 0;
    for (int i = 0; i < n; ++i) {
        const int v = ring[i];
        if (v <= 0)
            continue;
        if (v > 9999)
            return average;
        ++used;
        sum += v;
        if (v > high)
            high = v;
        if (v < low)
            low = v;
    }
    if (used < 4 || std::fabs(sum / used - average) > 30.0)
        return average;
    return (sum - high - low) / (used - 2);
}

// ---------------------------------------------------------------------------
// From the body then to the body now
// ---------------------------------------------------------------------------

/** Rows forward, left, up: the same turn as the game's EntToWorldMatrix. */
struct Axes {
    double row[3][3];
};

inline Axes AxesOf(const float* angles) {
    constexpr double rad = 3.14159265358979323846 / 180.0;
    const double sp = std::sin(angles[0] * rad), cp = std::cos(angles[0] * rad);
    const double sy = std::sin(angles[1] * rad), cy = std::cos(angles[1] * rad);
    const double sr = std::sin(angles[2] * rad), cr = std::cos(angles[2] * rad);
    Axes m;
    m.row[0][0] = cp * cy;
    m.row[0][1] = cp * sy;
    m.row[0][2] = -sp;
    m.row[1][0] = sr * sp * cy - cr * sy;
    m.row[1][1] = sr * sp * sy + cr * cy;
    m.row[1][2] = sr * cp;
    m.row[2][0] = cr * sp * cy + sr * sy;
    m.row[2][1] = cr * sp * sy - sr * cy;
    m.row[2][2] = cr * cp;
    return m;
}

inline bool SameAngles(const Place& a, const Place& b) {
    return std::memcmp(a.angles, b.angles, sizeof(a.angles)) == 0;
}

/** Turns a direction as the body turned between two places. */
inline void TurnVector(const Place& from, const Place& to, const float* in, float* out) {
    if (SameAngles(from, to)) {
        std::memmove(out, in, 3 * sizeof(float));
        return;
    }
    const Axes a = AxesOf(from.angles);
    const Axes b = AxesOf(to.angles);
    double r[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        const double along = in[0] * a.row[i][0] + in[1] * a.row[i][1] + in[2] * a.row[i][2];
        for (int k = 0; k < 3; ++k)
            r[k] += along * b.row[i][k];
    }
    for (int k = 0; k < 3; ++k)
        out[k] = static_cast<float>(r[k]);
}

/** Moves a point so that it lies on the body the same way as before. */
inline void MovePoint(const Place& from, const Place& to, const float* in, float* out) {
    float rel[3];
    for (int k = 0; k < 3; ++k)
        rel[k] = in[k] - from.origin[k];
    TurnVector(from, to, rel, rel);
    for (int k = 0; k < 3; ++k)
        out[k] = to.origin[k] + rel[k];
}

// ---------------------------------------------------------------------------
// Back to the bit
// ---------------------------------------------------------------------------

/** Gives every 4 bytes their old value, except those that somebody else changed
 *  after the body was moved (cur differs from moved). Returns how many. */
inline int RestoreWords(unsigned char* cur, const unsigned char* before,
                        const unsigned char* moved, std::size_t bytes) {
    int foreign = 0;
    for (std::size_t i = 0; i + 4 <= bytes; i += 4) {
        if (std::memcmp(cur + i, moved + i, 4) == 0)
            std::memcpy(cur + i, before + i, 4);
        else
            ++foreign;
    }
    return foreign;
}

/** Quake's list node inside an edict. */
struct Link {
    Link* prev;
    Link* next;
};

/** Puts a node that is in no list back between its old neighbours. False when
 *  these are no longer side by side. */
inline bool Relink(Link* node, Link* prev, Link* next) {
    if (!prev || !next || prev->next != next || next->prev != prev)
        return false;
    node->prev = prev;
    node->next = next;
    prev->next = node;
    next->prev = node;
    return true;
}

// ---------------------------------------------------------------------------
// Which attacks hit at once
// ---------------------------------------------------------------------------

/** attacks_e of the game: knife, both pistols, machine pistol, assault rifle,
 *  sniper, shotgun, machine gun, microwave gun. Thrown knife, slugs, rockets,
 *  grenades and flames fly or spread by themselves and stay as they are. */
inline bool HitsAtOnce(int attack) {
    switch (attack) {
    case 1:
    case 3:
    case 4:
    case 5:
    case 6:
    case 7:
    case 11:
    case 12:
    case 16:  // the microwave gun, both attacks
    case 17:
        return true;
    default:
        return false;
    }
}

}  // namespace lagcomp
