#pragma once

// `.dm2` export from captured packet frames (SPEC.md section 6).
//
// Pure function over one slot's PacketFrame list (file order). Emits stock
// client demo blocks {i32 length, bytes} terminated by i32 -1: one block per
// captured transmit (reliable increment, then unreliable payload — the same
// order Netchan_Transmit puts them in a datagram), blocks capped at 16 KiB
// (the client demo reader's buffer). Oversized reliable increments split
// only at message boundaries found by a conservative scanner; if none fits,
// the export refuses. Retail queues a player configstring and allow-download
// stufftexts ahead of serverdata in the first reliable increment, so the
// exporter parses that complete prefix and starts the demo at serverdata;
// an opaque/unparseable prefix refuses instead of guessing. The serverdata
// attractloop byte is rewritten to 1 (demo flag, as the stock recorder does).
// Any failure refuses the whole export — a partial/corrupt `.dm2` is never
// produced.

#include "server_demo_format.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace svdemo {

constexpr std::size_t kDm2BlockMax = 16384;
constexpr std::size_t kDm2OutputMax = 512u * 1024u * 1024u;

// Reliable-message ids the boundary scanner can measure (OpenMerc sv_msg.c /
// sv_send.c layouts). svc_spawnbaseline (16) is bit-packed and opaque.
constexpr std::uint8_t kSvcPrint = 11;
constexpr std::uint8_t kSvcStufftext = 13;
constexpr std::uint8_t kSvcServerdata = 14;
constexpr std::uint8_t kSvcConfigstring = 15;
constexpr std::uint8_t kSvcGhoulreliable = 26;
constexpr std::uint8_t kSvcFrame = 23;

struct Dm2Result {
    bool ok = false;
    std::string error;
    std::vector<std::uint8_t> bytes;
    int blocks = 0;
    int splits = 0;
};

namespace dm2detail {

inline bool RdU8(const std::vector<std::uint8_t>& b, std::size_t& p, std::uint8_t& v) {
    if (p + 1 > b.size())
        return false;
    v = b[p++];
    return true;
}
inline bool RdI16(const std::vector<std::uint8_t>& b, std::size_t& p, std::int16_t& v) {
    if (p + 2 > b.size())
        return false;
    v = static_cast<std::int16_t>(b[p] | (b[p + 1] << 8));
    p += 2;
    return true;
}
inline bool RdI32(const std::vector<std::uint8_t>& b, std::size_t& p, std::int32_t& v) {
    if (p + 4 > b.size())
        return false;
    const std::uint32_t u = static_cast<std::uint32_t>(b[p]) |
        (static_cast<std::uint32_t>(b[p + 1]) << 8) |
        (static_cast<std::uint32_t>(b[p + 2]) << 16) |
        (static_cast<std::uint32_t>(b[p + 3]) << 24);
    v = static_cast<std::int32_t>(u);
    p += 4;
    return true;
}
inline bool RdStr(const std::vector<std::uint8_t>& b, std::size_t& p) {
    while (p < b.size()) {
        if (b[p++] == 0)
            return true;
    }
    return false;
}

// Length of the reliable message at `off`, or 0 when it is opaque/truncated.
inline std::size_t ReliableMsgLen(const std::vector<std::uint8_t>& b, std::size_t off) {
    std::size_t p = off;
    std::uint8_t id = 0;
    if (!RdU8(b, p, id))
        return 0;
    switch (id) {
        case kSvcPrint: {
            std::uint8_t lvl = 0;
            if (!RdU8(b, p, lvl) || !RdStr(b, p))
                return 0;
            break;
        }
        case kSvcStufftext:
            if (!RdStr(b, p))
                return 0;
            break;
        case kSvcServerdata: {
            std::int32_t a = 0, c = 0;
            std::uint8_t x = 0, y = 0;
            std::int16_t num = 0;
            if (!RdI32(b, p, a) || !RdI32(b, p, c) || !RdU8(b, p, x) ||
                !RdU8(b, p, y) || !RdStr(b, p) || !RdI16(b, p, num) || !RdStr(b, p))
                return 0;
            break;
        }
        case kSvcConfigstring: {
            std::int16_t idx = 0, code = 0;
            if (!RdI16(b, p, idx) || !RdI16(b, p, code))
                return 0;
            if (code < 0 && !RdStr(b, p))
                return 0;
            break;
        }
        case kSvcGhoulreliable: {
            std::int16_t len = 0;
            if (!RdI16(b, p, len) || len < 0 || p + static_cast<std::size_t>(len) > b.size())
                return 0;
            p += static_cast<std::size_t>(len);
            break;
        }
        default:
            return 0;  // opaque (incl. spawnbaseline): never split inside
    }
    return p - off;
}

// Largest boundary in (0, cap] reachable by whole messages from `off`.
// Returns 0 when even the first message exceeds cap or is opaque.
inline std::size_t LastBoundaryWithin(const std::vector<std::uint8_t>& b, std::size_t off,
                                      std::size_t cap) {
    std::size_t best = 0;
    std::size_t p = off;
    while (p < b.size()) {
        const std::size_t len = ReliableMsgLen(b, p);
        if (len == 0)
            break;
        if (p - off + len > cap)
            break;
        p += len;
        best = p;
    }
    return best;
}

inline bool StartsWithWord(const std::vector<std::uint8_t>& b, std::size_t off,
                           std::size_t len, const char* word) {
    std::size_t i = 0;
    for (; word[i]; ++i) {
        if (off + i >= len)
            return false;
        char c = static_cast<char>(b[off + i]);
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
        if (c != word[i])
            return false;
    }
    return true;
}

// Header-phase de-interactivation (SPEC 6.2): remove the live client's
// chunk-request stufftexts ("cmd configstrings ...") and replace
// "cmd begin ..." with the stock demo header terminator
// "precache <spawncount>; reset_predn". A retail local demo server rejects
// the interactive forms on spawncount; a stock recorder never emits them.
// If the reliable increment hits an opaque message (spawnbaseline), the
// original bytes pass through verbatim — never corrupt what we cannot parse.
inline std::vector<std::uint8_t> TransformHeaderRel(const std::vector<std::uint8_t>& rel,
                                                    std::int32_t spawncount) {
    std::vector<std::uint8_t> out;
    out.reserve(rel.size() + 32);
    std::size_t p = 0;
    bool saw_begin = false;
    while (p < rel.size()) {
        const std::size_t len = ReliableMsgLen(rel, p);
        if (len == 0)
            return rel;  // opaque/truncated: verbatim, no partial transform
        bool drop = false;
        bool precache = false;
        if (rel[p] == kSvcStufftext) {
            // string payload at p+1, NUL-terminated within the message
            if (StartsWithWord(rel, p + 1, p + len, "cmd configstrings") ||
                StartsWithWord(rel, p + 1, p + len, "cmd ghoulstrings") ||
                StartsWithWord(rel, p + 1, p + len, "cmd baselines"))
                drop = true;
            else if (StartsWithWord(rel, p + 1, p + len, "cmd begin"))
                precache = true;
        }
        if (precache) {
            saw_begin = true;
            out.push_back(kSvcStufftext);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "precache %d; reset_predn\n",
                          static_cast<int>(spawncount));
            for (const char* s = buf; *s; ++s)
                out.push_back(static_cast<std::uint8_t>(*s));
            out.push_back(0);
        } else if (!drop) {
            out.insert(out.end(), rel.begin() + static_cast<std::ptrdiff_t>(p),
                       rel.begin() + static_cast<std::ptrdiff_t>(p + len));
        }
        p += len;
    }
    (void)saw_begin;
    return out;
}

inline void PutBlockHeader(std::vector<std::uint8_t>& out, std::size_t len) {
    const std::uint32_t v = static_cast<std::uint32_t>(len);
    out.push_back(static_cast<std::uint8_t>(v & 0xffu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffu));
}

inline void PutBlock(std::vector<std::uint8_t>& out, const std::uint8_t* data,
                     std::size_t len, int& blocks) {
    PutBlockHeader(out, len);
    out.insert(out.end(), data, data + len);
    ++blocks;
}

}  // namespace dm2detail

inline Dm2Result ExportDm2(std::vector<PacketFrame> pkts) {
    Dm2Result result;
    using namespace dm2detail;
    if (pkts.empty()) {
        result.error = "no packet data in this recording";
        return result;
    }
    // Locate serverdata in the concatenated reliable stream. Retail may
    // queue complete player-configstring/stufftext messages before it in the
    // first increment; those are discarded. The scanner is deliberately
    // conservative: an opaque message before serverdata means capture did
    // not start cleanly enough to prove where signon begins.
    std::vector<std::uint8_t> stream;
    for (const PacketFrame& p : pkts)
        stream.insert(stream.end(), p.rel.begin(), p.rel.end());
    std::size_t serverdata_off = static_cast<std::size_t>(-1);
    for (std::size_t pos = 0; pos < stream.size();) {
        if (stream[pos] == kSvcServerdata) {
            serverdata_off = pos;
            break;
        }
        const std::size_t len = ReliableMsgLen(stream, pos);
        if (len == 0)
            break;
        pos += len;
    }
    if (serverdata_off == static_cast<std::size_t>(-1)) {
        result.error = "reliable stream has no serverdata "
                       "(capture began after signon; re-record)";
        return result;
    }
    std::int32_t demo_spawncount = 0;
    {
        std::size_t p = serverdata_off;
        std::uint8_t id = 0;
        std::int32_t proto = 0;
        std::uint8_t attract = 0, dm = 0;
        std::int16_t num = 0;
        if (!RdU8(stream, p, id) || !RdI32(stream, p, proto) ||
            !RdI32(stream, p, demo_spawncount) || !RdU8(stream, p, attract) ||
            !RdU8(stream, p, dm) || !RdStr(stream, p) || !RdI16(stream, p, num) ||
            !RdStr(stream, p)) {
            result.error = "malformed serverdata";
            return result;
        }
    }
    // Patch attractloop=1 in the owning packet's rel bytes.
    {
        std::size_t need = serverdata_off + 9;  // id(1)+protocol(4)+spawncount(4)
        bool patched = false;
        for (PacketFrame& p : pkts) {
            if (need < p.rel.size()) {
                p.rel[need] = 1;
                patched = true;
                break;
            }
            need -= p.rel.size();
        }
        if (!patched) {
            result.error = "serverdata attractloop byte unreachable";
            return result;
        }
    }
    std::vector<std::uint8_t> out;
    out.reserve(stream.size() + pkts.size() * 8 + 4);
    int blocks = 0, splits = 0;
    std::size_t prefix_remaining = serverdata_off;
    bool in_header = true;
    std::size_t i = 0;
    while (i < pkts.size()) {
        // One transmit: chunks until (and including) the first without bit1.
        std::vector<std::uint8_t> rel;
        std::vector<std::uint8_t> unrel;
        while (i < pkts.size()) {
            const PacketFrame& src = pkts[i];
            rel.insert(rel.end(), src.rel.begin(), src.rel.end());
            unrel.insert(unrel.end(), src.unrel.begin(), src.unrel.end());
            const bool more = (src.flags & kPacketFlagReliableMore) != 0;
            ++i;
            if (!more)
                break;
        }
        if (rel.empty() && unrel.empty())
            continue;
        if (prefix_remaining > 0) {
            if (prefix_remaining >= rel.size()) {
                // Whole transmit precedes serverdata: drop it, unreliable
                // payload included, rather than emitting a pre-signon block.
                prefix_remaining -= rel.size();
                continue;
            }
            rel.erase(rel.begin(), rel.begin() + static_cast<std::ptrdiff_t>(prefix_remaining));
            prefix_remaining = 0;
        }
        const bool is_frame_tx = !unrel.empty() && unrel[0] == kSvcFrame;
        if (in_header && !is_frame_tx)
            rel = TransformHeaderRel(rel, demo_spawncount);
        if (is_frame_tx)
            in_header = false;
        // Emit rel in pieces at message boundaries; the final piece carries
        // this transmit's unreliable bytes, so pieces are sized with the
        // unrel tail already reserved.
        if (unrel.size() > kDm2BlockMax) {
            result.error = "unreliable payload exceeds demo block cap";
            result.bytes.clear();
            return result;
        }
        const std::size_t room = kDm2BlockMax - unrel.size();
        std::size_t off = 0;
        while (rel.size() - off + unrel.size() > kDm2BlockMax) {
            const std::size_t boundary = LastBoundaryWithin(rel, off, room);
            if (boundary <= off) {
                result.error = "reliable message larger than demo block cap";
                result.bytes.clear();
                return result;
            }
            PutBlock(out, rel.data() + off, boundary - off, blocks);
            ++splits;
            off = boundary;
            if (out.size() > kDm2OutputMax) {
                result.error = "export exceeds size cap";
                result.bytes.clear();
                return result;
            }
        }
        PutBlock(out, rel.data() + off, rel.size() - off, blocks);
        // Extend the just-written block over the unrel tail.
        out.insert(out.end(), unrel.begin(), unrel.end());
        {
            const std::uint32_t v =
                static_cast<std::uint32_t>(rel.size() - off + unrel.size());
            const std::size_t hdr = out.size() - unrel.size() - (rel.size() - off) - 4;
            out[hdr + 0] = static_cast<std::uint8_t>(v & 0xffu);
            out[hdr + 1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
            out[hdr + 2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
            out[hdr + 3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
        }
        if (out.size() > kDm2OutputMax) {
            result.error = "export exceeds size cap";
            result.bytes.clear();
            return result;
        }
    }
    PutBlockHeader(out, static_cast<std::size_t>(-1));
    result.ok = true;
    result.bytes = std::move(out);
    result.blocks = blocks;
    result.splits = splits;
    return result;
}

}  // namespace svdemo
