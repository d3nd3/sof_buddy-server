#pragma once

// Demomap index over a `.sbd` file (see SPEC.md sections 3.2 and 5).
//
// Pure and header-only like server_demo_format.h: the byte source is abstract
// so host tests drive a memory buffer while the server drives a FILE*.
// The scan is streaming — chunk payloads are skipped by seeking, streams are
// never loaded whole except explicit packet reads (which are capped).

#include "server_demo_format.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace svdemo {

struct ByteSource {
    virtual ~ByteSource() = default;
    virtual std::uint64_t Size() const = 0;
    virtual bool Read(std::uint64_t offset, void* dst, std::size_t n) = 0;
};

struct FrameEntry {
    std::uint32_t frame = 0;
    std::uint32_t time_ms = 0;
    std::uint64_t offset = 0;  // first CLIENT_FRAME chunk of this frame
};

struct DemoIndex {
    FileInfo header;
    std::vector<FrameEntry> frames;  // ascending, file order
    std::vector<RosterEntry> rosters;
    std::map<std::uint16_t, std::string> configstrings;
    bool has_end = false;
    EndInfo end;
    bool has_packets = false;
    std::uint64_t client_frames = 0;
    std::uint32_t first_frame = 0;
    std::uint32_t last_frame = 0;
    std::uint32_t first_time_ms = 0;
    std::uint32_t last_time_ms = 0;
};

inline bool ReadChunkHead(ByteSource& src, std::uint64_t offset, std::uint8_t& type,
                          std::uint8_t& flags, std::uint16_t& payload_size) {
    std::uint8_t head[4] = {};
    if (!src.Read(offset, head, sizeof(head)))
        return false;
    type = head[0];
    flags = head[1];
    payload_size = static_cast<std::uint16_t>(head[2] | (head[3] << 8));
    return true;
}

inline bool ReadChunkPayload(ByteSource& src, std::uint64_t payload_offset,
                             std::uint16_t payload_size,
                             std::vector<std::uint8_t>& out) {
    out.assign(payload_size, 0);
    if (payload_size == 0)
        return true;
    return src.Read(payload_offset, out.data(), payload_size);
}

// Builds the demomap index. Sets `err` (short reason) on failure.
inline bool BuildIndex(ByteSource& src, DemoIndex& idx, std::string& err) {
    idx = DemoIndex();
    const std::uint64_t size = src.Size();
    if (size < 16) {
        err = "file too small";
        return false;
    }
    const std::size_t window = static_cast<std::size_t>(size < 65536u ? size : 65536u);
    std::vector<std::uint8_t> head_bytes(window);
    if (!src.Read(0, head_bytes.data(), window)) {
        err = "read failed";
        return false;
    }
    {
        Cursor cur(head_bytes.data(), head_bytes.size());
        if (!ReadFileHeader(cur, idx.header)) {
            err = "bad header (magic/version)";
            return false;
        }
    }
    // header_size is authoritative for where chunks start.
    std::uint64_t offset = 0;
    {
        Cursor cur(head_bytes.data(), head_bytes.size());
        char magic[8] = {};
        std::uint16_t version = 0;
        std::uint16_t header_size = 0;
        if (!cur.Bytes(magic, sizeof(magic)) || !cur.U16(version) ||
            !cur.U16(header_size) || header_size == 0) {
            err = "bad header size";
            return false;
        }
        offset = header_size;
    }
    std::vector<std::uint8_t> payload;
    while (offset + 4 <= size) {
        std::uint8_t type = 0, flags = 0;
        std::uint16_t plen = 0;
        if (!ReadChunkHead(src, offset, type, flags, plen))
            break;
        const std::uint64_t payload_off = offset + 4;
        if (payload_off + plen > size) {
            err = "truncated chunk";
            return false;
        }
        switch (type) {
            case kChunkClientFrame: {
                // Frame/time/slot head is 12 bytes; payload_size covers it.
                if (plen < 12) {
                    err = "short CLIENT_FRAME";
                    return false;
                }
                std::uint8_t ph[12] = {};
                if (!src.Read(payload_off, ph, sizeof(ph))) {
                    err = "read failed";
                    return false;
                }
                const std::uint32_t frame = static_cast<std::uint32_t>(ph[0]) |
                    (static_cast<std::uint32_t>(ph[1]) << 8) |
                    (static_cast<std::uint32_t>(ph[2]) << 16) |
                    (static_cast<std::uint32_t>(ph[3]) << 24);
                const std::uint32_t tms = static_cast<std::uint32_t>(ph[4]) |
                    (static_cast<std::uint32_t>(ph[5]) << 8) |
                    (static_cast<std::uint32_t>(ph[6]) << 16) |
                    (static_cast<std::uint32_t>(ph[7]) << 24);
                if (idx.frames.empty() || idx.frames.back().frame != frame) {
                    FrameEntry e;
                    e.frame = frame;
                    e.time_ms = tms;
                    e.offset = offset;
                    idx.frames.push_back(e);
                }
                ++idx.client_frames;
                break;
            }
            case kChunkRoster: {
                if (!ReadChunkPayload(src, payload_off, plen, payload)) {
                    err = "read failed";
                    return false;
                }
                OwnedChunk oc;
                oc.type = type;
                oc.flags = flags;
                oc.payload = payload;
                RosterEntry entry;
                if (ParseRoster(oc, entry))
                    idx.rosters.push_back(std::move(entry));
                break;
            }
            case kChunkConfigString: {
                if (!ReadChunkPayload(src, payload_off, plen, payload)) {
                    err = "read failed";
                    return false;
                }
                OwnedChunk oc;
                oc.type = type;
                oc.flags = flags;
                oc.payload = payload;
                ConfigString cs;
                if (ParseConfigString(oc, cs))
                    idx.configstrings[cs.index] = std::move(cs.value);
                break;
            }
            case kChunkEnd: {
                if (!ReadChunkPayload(src, payload_off, plen, payload)) {
                    err = "read failed";
                    return false;
                }
                OwnedChunk oc;
                oc.type = type;
                oc.flags = flags;
                oc.payload = payload;
                if (ParseEnd(oc, idx.end))
                    idx.has_end = true;
                break;
            }
            case kChunkPacketFrame:
                idx.has_packets = true;
                break;
            default:
                break;  // EVENT and unknown chunks: not indexed
        }
        offset += 4 + plen;
    }
    if (!idx.frames.empty()) {
        idx.first_frame = idx.frames.front().frame;
        idx.last_frame = idx.frames.back().frame;
        idx.first_time_ms = idx.frames.front().time_ms;
        idx.last_time_ms = idx.frames.back().time_ms;
    }
    return true;
}

// Greatest entry index whose time_ms <= target; -1 when before the first.
inline int FrameIndexAtOrBefore(const DemoIndex& idx, std::uint32_t time_ms) {
    int lo = 0, hi = static_cast<int>(idx.frames.size()) - 1, ans = -1;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        if (idx.frames[static_cast<std::size_t>(mid)].time_ms <= time_ms) {
            ans = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return ans;
}

// Reads all CLIENT_FRAMEs of one indexed frame (slots in file order).
inline bool ReadFrameGroup(ByteSource& src, const DemoIndex& idx, std::size_t entry_index,
                           std::vector<ClientFrame>& out) {
    out.clear();
    if (entry_index >= idx.frames.size())
        return false;
    const FrameEntry& entry = idx.frames[entry_index];
    const std::uint64_t bound = entry_index + 1 < idx.frames.size()
                                    ? idx.frames[entry_index + 1].offset
                                    : src.Size();
    std::uint64_t offset = entry.offset;
    std::vector<std::uint8_t> payload;
    while (offset + 4 <= bound) {
        std::uint8_t type = 0, flags = 0;
        std::uint16_t plen = 0;
        if (!ReadChunkHead(src, offset, type, flags, plen))
            return false;
        const std::uint64_t payload_off = offset + 4;
        if (payload_off + plen > bound && type == kChunkClientFrame)
            return false;
        if (type == kChunkEnd)
            break;
        if (type == kChunkClientFrame) {
            if (!ReadChunkPayload(src, payload_off, plen, payload))
                return false;
            OwnedChunk oc;
            oc.type = type;
            oc.flags = flags;
            oc.payload = payload;
            ClientFrame cf;
            if (!ParseClientFrame(oc, cf))
                return false;
            if (cf.frame != entry.frame)
                break;
            out.push_back(std::move(cf));
        }
        offset += 4 + plen;
    }
    return true;
}

// Reads every PACKET_FRAME for one 0-based slot, in file order. Fails if the
// accumulated rel+unrel bytes exceed `max_total_bytes` (anti-OOM guard).
inline bool ReadPackets(ByteSource& src, const DemoIndex& idx, std::uint8_t slot0,
                        std::vector<PacketFrame>& out, std::size_t max_total_bytes) {
    out.clear();
    std::size_t total = 0;
    std::uint64_t offset = 0;
    {
        // Re-derive chunk start from the header window size field.
        std::uint8_t hb[12] = {};
        if (!src.Read(0, hb, sizeof(hb)))
            return false;
        const std::uint16_t header_size =
            static_cast<std::uint16_t>(hb[10] | (hb[11] << 8));
        if (header_size == 0 || header_size > src.Size())
            return false;
        offset = header_size;
    }
    (void)idx;
    std::vector<std::uint8_t> payload;
    while (offset + 4 <= src.Size()) {
        std::uint8_t type = 0, flags = 0;
        std::uint16_t plen = 0;
        if (!ReadChunkHead(src, offset, type, flags, plen))
            return false;
        const std::uint64_t payload_off = offset + 4;
        if (payload_off + plen > src.Size())
            return false;
        if (type == kChunkPacketFrame) {
            if (!ReadChunkPayload(src, payload_off, plen, payload))
                return false;
            OwnedChunk oc;
            oc.type = type;
            oc.flags = flags;
            oc.payload = payload;
            PacketFrame pkt;
            if (!ParsePacketFrame(oc, pkt))
                return false;
            if (pkt.slot == slot0) {
                total += pkt.rel.size() + pkt.unrel.size();
                if (total > max_total_bytes)
                    return false;
                out.push_back(std::move(pkt));
            }
        }
        offset += 4 + plen;
    }
    return true;
}

}  // namespace svdemo
