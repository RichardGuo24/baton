#include "baton/wal.h"

// Headers you will likely need: <fcntl.h> (open), <unistd.h> (write, fsync, close, ftruncate),
// <cerrno> and <cstring> (strerror) for error messages.
#include <array>

#include "baton/todo.h"

namespace baton {

// ---------------------------------------------------------------------------------------------
// CRC-32
//
// Why a checksum at all: after a crash the tail of the log can hold garbage. The kernel may have
// written some of a record's pages to disk and not others, so a record can be cut short or contain
// stale bytes. The length field alone can't tell "good record" from "right length, wrong bytes".
// A CRC over the record body can: if even one bit differs, the CRC almost certainly won't match.
//
// Why CRC-32 and not a cryptographic hash: we are detecting accidents (torn writes, bit rot), not
// attackers. CRC-32 is cheap, 4 bytes, and is the same checksum zlib, PNG and gzip use, so test
// vectors are easy to find ("123456789" -> 0xCBF43926).
//
// How it works: treat the data as one huge binary polynomial and take its remainder modulo a fixed
// 33-bit polynomial (0x04C11DB7). The remainder is the CRC. "Reflected" means bits are processed
// least-significant first, which flips the polynomial to 0xEDB88320. Like zlib, we start from
// 0xFFFFFFFF and invert at the end, so leading zero bytes still change the result.
//
// The table: processing one bit at a time costs 8 steps per byte. The result of those 8 steps
// depends only on the low byte of the running CRC XOR the input byte, so we precompute all 256
// outcomes once (at compile time, via constexpr) and do one lookup per byte instead.
// ---------------------------------------------------------------------------------------------

namespace {

constexpr uint32_t kCrcPolynomial = 0xEDB88320u;  // 0x04C11DB7 with its bits reversed

constexpr std::array<uint32_t, 256> make_crc_table() {
    std::array<uint32_t, 256> table{};
    for (uint32_t byte = 0; byte < 256; ++byte) {
        uint32_t c = byte;
        // The bit-at-a-time algorithm: if the low bit is set, shift and XOR in the polynomial
        // (the "subtract" step of polynomial division over GF(2)); otherwise just shift.
        for (int bit = 0; bit < 8; ++bit) {
            c = (c & 1u) ? (c >> 1) ^ kCrcPolynomial : (c >> 1);
        }
        table[byte] = c;
    }
    return table;
}

constexpr std::array<uint32_t, 256> kCrcTable = make_crc_table();

// Little-endian helpers. We build the bytes with shifts instead of memcpy'ing a uint32_t, so the
// file format is the same no matter which CPU wrote it (the design doc fixes little-endian).
void put_u32_le(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

uint32_t get_u32_le(std::string_view in) {
    // Cast through unsigned char: char may be signed, and sign extension would smear 1-bits
    // across the high bytes for any byte >= 0x80.
    auto b = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(in[i])); };
    return b(0) | (b(1) << 8) | (b(2) << 16) | (b(3) << 24);
}

}  // namespace

uint32_t crc32(std::string_view data) {
    uint32_t c = 0xFFFFFFFFu;
    for (char ch : data) {
        uint8_t index = static_cast<uint8_t>(c ^ static_cast<unsigned char>(ch));
        c = kCrcTable[index] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------------------------
// Record encoding
//
//   [ len : u32 ][ crc32 : u32 ][ type : u8 ][ payload : len - 1 bytes ]
//
// Length first, so a reader knows how many bytes to expect before it can check anything. The CRC
// covers type + payload ("the body"), not the length: a corrupted length shows up as either a
// short read (Incomplete) or a body whose CRC doesn't match (Corrupt).
// ---------------------------------------------------------------------------------------------

std::string encode_record(const Record& r) {
    // The body is what the length and CRC describe.
    std::string body;
    body.reserve(1 + r.payload.size());
    body.push_back(static_cast<char>(r.type));
    body += r.payload;

    std::string out;
    out.reserve(kRecordHeaderBytes + body.size());
    put_u32_le(out, static_cast<uint32_t>(body.size()));
    put_u32_le(out, crc32(body));
    out += body;
    return out;
}

DecodeResult decode_record(std::string_view buf) {
    DecodeResult result;

    // Not even a full header: the crash happened while the first 8 bytes were being written.
    if (buf.size() < kRecordHeaderBytes) {
        result.status = DecodeStatus::Incomplete;
        return result;
    }

    uint32_t len = get_u32_le(buf.substr(0, 4));
    uint32_t expected_crc = get_u32_le(buf.substr(4, 4));

    // Every body has at least the type byte, so len == 0 is never something we wrote. Zeros are
    // also what a file reads as if its size grew but the data never reached disk, so treat a zero
    // length as damage rather than as an empty record.
    if (len == 0) {
        result.status = DecodeStatus::Corrupt;
        return result;
    }

    // The header promises more bytes than we have: the write was cut short.
    //
    // Note the ambiguity: a length field damaged in the MIDDLE of the log could also claim more
    // bytes than remain, and would look like a torn tail here. decode_record can't tell the two
    // apart on its own; replay (step 3) decides what to do, and the design doc treats any bad
    // record at the end of the file as a torn tail.
    if (buf.size() - kRecordHeaderBytes < len) {
        result.status = DecodeStatus::Incomplete;
        return result;
    }

    std::string_view body = buf.substr(kRecordHeaderBytes, len);
    if (crc32(body) != expected_crc) {
        result.status = DecodeStatus::Corrupt;
        return result;
    }

    // Only now, with the CRC checked, do we trust the type byte. An unknown type here would mean
    // a bug in our own encoder (the CRC says these are the bytes we wrote), so we still pass it
    // through and let the mutation decoder reject it with a clear error.
    result.status = DecodeStatus::Ok;
    result.record.type = static_cast<RecordType>(static_cast<uint8_t>(body[0]));
    result.record.payload = std::string(body.substr(1));
    result.consumed = kRecordHeaderBytes + len;
    return result;
}

WalWriter::WalWriter(const std::string& path) {
    (void)path;
    todo("WalWriter::WalWriter");
}

WalWriter::~WalWriter() {
    // TODO(richard): close fd_ if it is open.
}

void WalWriter::append(const Record& r) {
    (void)r;
    todo("WalWriter::append");
}

void WalWriter::sync() { todo("WalWriter::sync"); }

ReplayResult replay_wal(const std::string& path) {
    (void)path;
    todo("replay_wal");
}

}  // namespace baton
