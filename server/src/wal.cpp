#include "baton/wal.h"

#include <fcntl.h>   // open
#include <unistd.h>  // read, write, fsync, close, ftruncate

#include <array>
#include <cerrno>
#include <cstring>  // strerror
#include <filesystem>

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
    // apart on its own; replay_wal resolves it by scanning for valid records further on.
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

// ---------------------------------------------------------------------------------------------
// WalWriter
//
// append() only copies bytes into buffer_. sync() is the one place we touch the disk: write the
// whole buffer, then fsync. The event loop calls sync() once per iteration, after every request in
// that iteration has been appended (group commit), and sends no reply until it returns.
// ---------------------------------------------------------------------------------------------

namespace {

// "what: path: strerror(errno)". Read errno immediately: any later libc call may overwrite it.
[[noreturn]] void throw_errno(const std::string& what, const std::string& path) {
    int err = errno;
    throw WalError(what + " " + path + ": " + std::strerror(err));
}

// fsync the directory that contains `path`.
//
// Why: a file's name lives in its directory, not in the file. fsync(fd) makes the file's data and
// size durable, but after a power loss a freshly created file can still be missing from the
// directory if the directory itself was never flushed. Then the log, and every record we
// acknowledged, would vanish. So the first time we create the log, we flush the directory too.
// (A kill -9 doesn't need this, because the kernel's cache survives a process crash; a power cut
// does.)
void fsync_parent_dir(const std::string& path) {
    std::filesystem::path dir = std::filesystem::path(path).parent_path();
    if (dir.empty()) dir = ".";
    // O_RDONLY is enough: fsync works on any fd, and a directory can't be opened for writing.
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) throw_errno("cannot open WAL directory", dir.string());
    if (::fsync(dfd) != 0) {
        int err = errno;
        ::close(dfd);
        errno = err;
        throw_errno("cannot fsync WAL directory", dir.string());
    }
    ::close(dfd);
}

}  // namespace

WalWriter::WalWriter(const std::string& path) {
    // Flags:
    //   O_WRONLY   we only ever write; replay opens the file separately to read it.
    //   O_APPEND   every write() lands at the current end of the file, even if something else
    //              moved the offset. The log only ever grows at the end.
    //   O_CLOEXEC  don't leak the fd into child processes (good hygiene for any server fd).
    //
    // First try to open an existing log without O_CREAT, so we know whether we are creating it.
    // Only a new file needs its directory entry fsync'd (see fsync_parent_dir).
    fd_ = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd_ < 0 && errno == ENOENT) {
        // O_EXCL: fail rather than silently share the file if one appeared in between.
        // 0644: owner read/write, everyone else read (so `strings baton.wal` works for anyone).
        fd_ = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd_ < 0) throw_errno("cannot create WAL", path);
        try {
            fsync_parent_dir(path);
        } catch (...) {
            ::close(fd_);  // the destructor won't run for a constructor that throws
            fd_ = -1;
            throw;
        }
    } else if (fd_ < 0) {
        throw_errno("cannot open WAL", path);
    }
}

WalWriter::~WalWriter() {
    // Close only. We deliberately do NOT flush buffer_ here: anything still in it was never
    // acknowledged to a client, and a destructor has no way to report a failed write. Dropping it
    // is the same outcome as crashing a moment earlier, which the protocol already allows.
    if (fd_ >= 0) ::close(fd_);
}

void WalWriter::append(const Record& r) {
    buffer_ += encode_record(r);
    pending_records_ += 1;
}

void WalWriter::sync() {
    // Nothing appended this iteration (only reads or errors): no write, no fsync. Everything
    // earlier was already made durable by the previous sync().
    if (buffer_.empty()) return;

    // write() may write fewer bytes than asked: a "short write". On a regular file this is rare
    // but allowed (a signal arriving mid-write, the disk nearly full, a size limit), so we keep
    // calling write() on the rest until every byte is in. `off` tracks how far we've got.
    size_t off = 0;
    while (off < buffer_.size()) {
        ssize_t n = ::write(fd_, buffer_.data() + off, buffer_.size() - off);
        if (n < 0) {
            // EINTR: a signal interrupted the call before it wrote anything. Not an error; retry.
            if (errno == EINTR) continue;
            // Anything else (ENOSPC disk full, EIO, ...) is fatal. Some bytes of this batch may
            // already be in the file. That's fine: they form a torn tail, which replay cuts off,
            // and no client was told "ok" for any of them.
            throw_errno("write to WAL failed for", "fd " + std::to_string(fd_));
        }
        off += static_cast<size_t>(n);
    }

    // write() only copied the bytes into the kernel's page cache. They survive a crash of this
    // process but not a power cut. fsync() blocks until the data (and the file's size) is on
    // stable storage. Only after it returns may the event loop send the held replies.
    //
    // fsync vs fdatasync: fdatasync skips metadata like timestamps but still flushes the file size,
    // which is all an append needs, so it would be slightly cheaper. We use fsync, as the design
    // doc says; switching is a candidate for the week 5 benchmarks.
    //
    // No retry on failure. After a failed fsync, Linux may have dropped the dirty pages and marked
    // them clean, so a second fsync can "succeed" without the data ever reaching disk
    // (PostgreSQL's 2018 "fsyncgate"). The caller must treat this as fatal: exit, then recover
    // from what is actually on disk.
    //
    // That includes EINTR: unlike write(), fsync on a Linux regular file isn't interrupted by
    // signals, so we don't special-case it. Every failure is fatal; that's the simple rule.
    if (::fsync(fd_) != 0) throw_errno("fsync of WAL failed for", "fd " + std::to_string(fd_));

    // Clear only after success. If we threw above, the process is about to exit anyway.
    buffer_.clear();
    fsyncs_ += 1;
    records_synced_ += pending_records_;
    pending_records_ = 0;
}

// ---------------------------------------------------------------------------------------------
// Replay
//
// Read the whole log, decode records front to back, and stop at the first one that isn't Ok.
// Everything before that point is the log. What follows it is either:
//
//   a torn tail: the crash happened during the last sync(), so the end of the file holds part
//     of a batch that was never fsync'd, and no client heard "ok" for it. Normal; cut it off.
//
//   real damage: a bad record with good records AFTER it. A crash only ever damages the end of
//     the file, so this is disk corruption or a bug. Those later records may have been
//     acknowledged, and dropping them would silently lose committed work. Refuse to start.
//
// How we tell them apart: scan forward from the bad spot, trying to decode a record at every
// byte offset. If any valid record turns up, it's damage. This also covers the case decode_record
// can't resolve alone: a length field damaged so it points past the end of the file looks just
// like a torn write, but the records after it are still there for the scan to find.
//
// Could the scan find a "valid record" by accident? It would need the stored CRC to match,
// roughly 1 in 4 billion per offset. And it can't lock onto a fake record inside a JSON payload:
// a real header's length bytes include 0x00 (every record is far below 16 MiB), and the JSON
// encoder never emits a raw NUL byte.
// ---------------------------------------------------------------------------------------------

namespace {

// Read the whole file into memory. read() may return fewer bytes than asked (a "short read") even
// on a regular file, so we loop until it returns 0, which means end of file.
std::string read_whole_file(int fd, const std::string& path) {
    std::string data;
    char chunk[64 * 1024];
    for (;;) {
        ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            throw_errno("cannot read WAL", path);
        }
        if (n == 0) return data;
        data.append(chunk, static_cast<size_t>(n));
    }
}

// Cut the file back to `size` bytes and make that durable before anything is appended.
//
// Why fsync here: if the truncation were only in the page cache and we crashed again, the old
// garbage tail could come back, now sitting BEFORE the new records we appended. The next
// replay would see damage in the middle and refuse to start.
void truncate_durably(const std::string& path, uint64_t size) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) throw_errno("cannot open WAL to truncate", path);
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0 || ::fsync(fd) != 0) {
        int err = errno;
        ::close(fd);
        errno = err;
        throw_errno("cannot truncate WAL", path);
    }
    ::close(fd);
}

}  // namespace

ReplayResult replay_wal(const std::string& path) {
    ReplayResult result;

    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        // No log yet: first start. That's an empty log, not an error.
        if (errno == ENOENT) return result;
        throw_errno("cannot open WAL", path);
    }
    std::string data;
    try {
        data = read_whole_file(fd, path);
    } catch (...) {
        ::close(fd);
        throw;
    }
    ::close(fd);

    std::string_view rest(data);
    size_t off = 0;
    while (off < data.size()) {
        DecodeResult d = decode_record(rest.substr(off));
        if (d.status != DecodeStatus::Ok) break;
        result.records.push_back(std::move(d.record));
        off += d.consumed;
    }
    result.valid_bytes = off;

    if (off == data.size()) return result;  // clean end: every byte was part of a good record

    // Something bad starts at `off`. Is there a valid record anywhere after it?
    for (size_t probe = off + 1; probe + kRecordHeaderBytes < data.size(); ++probe) {
        if (decode_record(rest.substr(probe)).status == DecodeStatus::Ok) {
            throw WalError("The write-ahead log " + path + " is damaged at byte " +
                           std::to_string(off) + ", and valid records follow at byte " +
                           std::to_string(probe) +
                           ", so this is not a torn write from a crash. Refusing to start rather "
                           "than drop records that may have been acknowledged. Restore the log "
                           "from a backup, or truncate it to " +
                           std::to_string(off) + " bytes to accept losing everything after that.");
        }
    }

    // Nothing valid after it: a torn tail. Cut it off so new records start on a clean boundary.
    truncate_durably(path, off);
    result.truncated_tail = true;
    return result;
}

}  // namespace baton
