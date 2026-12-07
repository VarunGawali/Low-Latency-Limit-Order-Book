#pragma once

// Order-entry wire protocol: fixed-size binary messages over TCP.
//
// Every message starts with a 4-byte header {u16 length, u8 type, u8 reserved}.
// `length` is the whole message including the header, so the reader can split
// the TCP byte stream into messages without knowing every type (framing).
//
// All integers are little-endian and structs are packed (no padding), in the
// same spirit as exchange protocols like NASDAQ OUCH. Senders memcpy a struct
// onto the wire, and receivers memcpy bytes back into one. Never take a
// reference to a packed field; read fields by value.
//
//   client -> server: NewOrder 'N', Cancel 'X', Modify 'M'
//   server -> client: ExecReport 'E' (one per request), Fill 'F' (one per execution, to each side)
//
// Market-data feed (separate port, server -> subscriber only):
//   Snapshot 'S' {seq, n} followed by n Level messages = the whole book as of seq,
//   then a live stream of Level 'L' (a level's new total; qty 0 = removed) and
//   Trade 'T'. Every live message's seq is exactly one more than the previous,
//   so subscribers can detect gaps.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lob::net {

enum class MsgType : std::uint8_t {
    NewOrder   = 'N',
    Cancel     = 'X',
    Modify     = 'M',
    ExecReport = 'E',
    Fill       = 'F',
    MdSnapshot = 'S',
    MdLevel    = 'L',
    MdTrade    = 'T',
};

#pragma pack(push, 1)

struct Header {
    std::uint16_t length;
    MsgType       type;
    std::uint8_t  reserved;
};

struct NewOrderMsg {
    Header        hdr;
    std::uint64_t client_order_id;  // unique per session, chosen by the client
    std::uint8_t  side;             // 0 = buy, 1 = sell
    std::uint8_t  order_type;       // 0 = limit, 1 = market
    std::uint16_t pad;
    std::uint32_t qty;
    std::int64_t  price;            // ticks
    std::uint64_t user_ref;         // echoed on the ExecReport (e.g. a send timestamp)
};

struct CancelMsg {
    Header        hdr;
    std::uint64_t client_order_id;
    std::uint64_t user_ref;
};

struct ModifyMsg {
    Header        hdr;
    std::uint64_t client_order_id;
    std::uint32_t qty;
    std::uint32_t pad;
    std::int64_t  price;
    std::uint64_t user_ref;
};

struct ExecReportMsg {
    Header        hdr;
    std::uint64_t client_order_id;
    std::uint8_t  request;          // MsgType of the request this answers ('N', 'X', 'M')
    std::uint8_t  status;           // lob::Status
    std::uint8_t  reason;           // lob::RejectReason
    std::uint8_t  pad;
    std::uint32_t filled;
    std::uint32_t remaining;
    std::uint64_t user_ref;
};

struct FillMsg {
    Header        hdr;
    std::uint64_t client_order_id;  // the receiving session's own order
    std::uint8_t  side;             // that order's side
    std::uint8_t  liquidity;        // 'A' = added (maker), 'R' = removed (taker)
    std::uint16_t pad;
    std::uint32_t qty;
    std::int64_t  price;
    std::uint64_t match_id;         // same id on both sides of an execution
};

struct MdSnapshotMsg {
    Header        hdr;
    std::uint64_t seq;     // the book below is the state after message `seq`
    std::uint32_t levels;  // number of MdLevel messages that follow
    std::uint32_t pad;
};

struct MdLevelMsg {
    Header        hdr;
    std::uint64_t seq;
    std::int64_t  price;
    std::uint32_t qty;     // new total at this price; 0 = level removed
    std::uint32_t orders;
    std::uint8_t  side;    // 0 = bid, 1 = ask
    std::uint8_t  pad[3];
};

struct MdTradeMsg {
    Header        hdr;
    std::uint64_t seq;
    std::int64_t  price;
    std::uint32_t qty;
    std::uint8_t  aggressor;  // side of the taker: 0 = buy, 1 = sell
    std::uint8_t  pad[3];
    std::uint64_t match_id;   // same id as the Fill messages for this execution
};

#pragma pack(pop)

static_assert(sizeof(MdSnapshotMsg) == 20);
static_assert(sizeof(MdLevelMsg) == 32);
static_assert(sizeof(MdTradeMsg) == 36);
static_assert(sizeof(Header) == 4);
static_assert(sizeof(NewOrderMsg) == 36);
static_assert(sizeof(CancelMsg) == 20);
static_assert(sizeof(ModifyMsg) == 36);
static_assert(sizeof(ExecReportMsg) == 32);
static_assert(sizeof(FillMsg) == 36);

constexpr std::size_t kMaxMessageSize = 64;

// Expected length for a message type, or 0 if the type is unknown.
constexpr std::size_t expected_length(MsgType t) noexcept {
    switch (t) {
        case MsgType::NewOrder:   return sizeof(NewOrderMsg);
        case MsgType::Cancel:     return sizeof(CancelMsg);
        case MsgType::Modify:     return sizeof(ModifyMsg);
        case MsgType::ExecReport: return sizeof(ExecReportMsg);
        case MsgType::Fill:       return sizeof(FillMsg);
        case MsgType::MdSnapshot: return sizeof(MdSnapshotMsg);
        case MsgType::MdLevel:    return sizeof(MdLevelMsg);
        case MsgType::MdTrade:    return sizeof(MdTradeMsg);
    }
    return 0;
}

enum class FrameStatus { Incomplete, Ready, Invalid };

struct Frame {
    FrameStatus status;
    MsgType     type;
    std::size_t length;
};

// Inspect the start of a receive buffer. Ready means a complete, well-formed
// message of `length` bytes is at buf[0]. Invalid means the stream is corrupt
// (unknown type or wrong length), and the connection should be dropped.
inline Frame peek_frame(const char* buf, std::size_t avail) noexcept {
    if (avail < sizeof(Header)) return {FrameStatus::Incomplete, MsgType::NewOrder, 0};
    Header h;
    std::memcpy(&h, buf, sizeof h);
    const std::size_t want = expected_length(h.type);
    if (want == 0 || h.length != want) return {FrameStatus::Invalid, h.type, h.length};
    if (avail < want) return {FrameStatus::Incomplete, h.type, want};
    return {FrameStatus::Ready, h.type, want};
}

template <class Msg>
Msg make(MsgType type) noexcept {
    Msg m;
    std::memset(&m, 0, sizeof m);
    m.hdr.length = static_cast<std::uint16_t>(sizeof(Msg));
    m.hdr.type = type;
    return m;
}

template <class Msg>
Msg read_as(const char* buf) noexcept {
    Msg m;
    std::memcpy(&m, buf, sizeof m);
    return m;
}

}  // namespace lob::net
