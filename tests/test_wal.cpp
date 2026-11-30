// Spec tests for the WAL. Remove DISABLED_ as you implement wal.cpp.

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>

#include "baton/wal.h"

using namespace baton;
namespace fs = std::filesystem;

namespace {
std::string temp_path(const char* name) {
    return (fs::temp_directory_path() / (std::string("baton_test_") + name + "_" +
                                         std::to_string(::getpid()) + ".wal"))
        .string();
}
std::string read_all(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
}  // namespace

TEST(Wal, Crc32KnownVector) {
    EXPECT_EQ(crc32("123456789"), 0xCBF43926u);
    EXPECT_EQ(crc32(""), 0u);
}

TEST(Wal, EncodeDecodeRoundTrip) {
    Record r{RecordType::Note, R"({"task":1,"text":"hi"})"};
    std::string bytes = encode_record(r);
    EXPECT_EQ(bytes.size(), kRecordHeaderBytes + 1 + r.payload.size());
    DecodeResult d = decode_record(bytes);
    ASSERT_EQ(d.status, DecodeStatus::Ok);
    EXPECT_EQ(d.record, r);
    EXPECT_EQ(d.consumed, bytes.size());
}

TEST(Wal, DecodeDetectsTornAndCorrupt) {
    std::string bytes = encode_record(Record{RecordType::Create, "{}"});
    EXPECT_EQ(decode_record(std::string_view(bytes).substr(0, bytes.size() - 1)).status,
              DecodeStatus::Incomplete);
    EXPECT_EQ(decode_record(std::string_view(bytes).substr(0, 3)).status, DecodeStatus::Incomplete);
    std::string flipped = bytes;
    flipped.back() ^= 0x01;
    EXPECT_EQ(decode_record(flipped).status, DecodeStatus::Corrupt);
}

// Bytes >= 0x80 catch sign-extension bugs when reading the little-endian length and CRC (char is
// signed on x86). A 300-byte payload makes the length's second byte non-zero, so byte order matters.
TEST(Wal, EncodeIsLittleEndianAndHandlesHighBytes) {
    Record r{RecordType::Expire, std::string(300, '\xff')};
    std::string bytes = encode_record(r);
    // len = 1 (type) + 300 = 301 = 0x012D, least significant byte first.
    EXPECT_EQ(static_cast<unsigned char>(bytes[0]), 0x2D);
    EXPECT_EQ(static_cast<unsigned char>(bytes[1]), 0x01);
    EXPECT_EQ(bytes[2], 0);
    EXPECT_EQ(bytes[3], 0);
    EXPECT_EQ(static_cast<unsigned char>(bytes[8]), static_cast<uint8_t>(RecordType::Expire));
    DecodeResult d = decode_record(bytes);
    ASSERT_EQ(d.status, DecodeStatus::Ok);
    EXPECT_EQ(d.record, r);
}

// Replay decodes a whole file by calling decode_record repeatedly, advancing by `consumed`.
TEST(Wal, DecodeBackToBackRecords) {
    Record a{RecordType::Create, R"({"title":"a"})"};
    Record b{RecordType::Claim, R"({"task":1})"};
    std::string bytes = encode_record(a) + encode_record(b);

    DecodeResult first = decode_record(bytes);
    ASSERT_EQ(first.status, DecodeStatus::Ok);
    EXPECT_EQ(first.record, a);

    DecodeResult second = decode_record(std::string_view(bytes).substr(first.consumed));
    ASSERT_EQ(second.status, DecodeStatus::Ok);
    EXPECT_EQ(second.record, b);
    EXPECT_EQ(first.consumed + second.consumed, bytes.size());
}

// A record whose stored CRC was damaged (rather than its body) is also Corrupt.
TEST(Wal, DecodeDetectsDamagedCrcField) {
    std::string bytes = encode_record(Record{RecordType::Note, "x"});
    bytes[5] ^= 0x10;
    EXPECT_EQ(decode_record(bytes).status, DecodeStatus::Corrupt);
}

// A zero length is never written by encode_record (the type byte is always there). Zeros are what a
// file shows when its size was extended but the data never reached disk, so they count as damage.
TEST(Wal, DecodeTreatsZeroLengthAsCorrupt) {
    std::string zeros(16, '\0');
    EXPECT_EQ(decode_record(zeros).status, DecodeStatus::Corrupt);
}

// append() must not touch the disk; only sync() does. That is what lets one fsync cover a batch.
TEST(Wal, WriterBuffersUntilSync) {
    std::string p = temp_path("buffer");
    fs::remove(p);
    Record a{RecordType::Create, "a"};
    Record b{RecordType::Note, "b"};
    {
        WalWriter w(p);
        EXPECT_TRUE(fs::exists(p));  // created on open
        w.append(a);
        w.append(b);
        EXPECT_EQ(read_all(p).size(), 0u);  // still only in memory
        w.sync();
        EXPECT_EQ(w.pending_bytes(), 0u);
        EXPECT_EQ(read_all(p), encode_record(a) + encode_record(b));
        w.sync();  // nothing pending: a no-op, file unchanged
        EXPECT_EQ(read_all(p), encode_record(a) + encode_record(b));
    }
    fs::remove(p);
}

// Unsynced records were never acknowledged, so the destructor drops them instead of writing.
TEST(Wal, WriterDestructorDropsUnsyncedRecords) {
    std::string p = temp_path("drop");
    fs::remove(p);
    {
        WalWriter w(p);
        w.append(Record{RecordType::Create, "never acked"});
    }
    EXPECT_EQ(read_all(p).size(), 0u);
    fs::remove(p);
}

// Restarting the server reopens the same log; new records must go after the old ones (O_APPEND),
// not overwrite them from offset 0.
TEST(Wal, ReopenedWriterAppends) {
    std::string p = temp_path("reopen");
    fs::remove(p);
    Record a{RecordType::Create, "first run"};
    Record b{RecordType::Create, "second run"};
    {
        WalWriter w(p);
        w.append(a);
        w.sync();
    }
    {
        WalWriter w(p);
        w.append(b);
        w.sync();
    }
    EXPECT_EQ(read_all(p), encode_record(a) + encode_record(b));
    fs::remove(p);
}

TEST(Wal, WriterOpenFailureThrows) {
    EXPECT_THROW(WalWriter("/nonexistent-dir-for-baton-tests/baton.wal"), WalError);
}

// /dev/full is a Linux device whose writes always fail with ENOSPC, so it exercises the
// disk-full path for real: sync() must throw, not loop forever or report success.
TEST(Wal, SyncFailureThrows) {
    if (!fs::exists("/dev/full")) GTEST_SKIP() << "/dev/full is Linux-only";
    WalWriter w("/dev/full");
    w.append(Record{RecordType::Create, "x"});
    EXPECT_THROW(w.sync(), WalError);
}

TEST(Wal, WriterThenReplay) {
    std::string p = temp_path("replay");
    fs::remove(p);
    {
        WalWriter w(p);
        w.append(Record{RecordType::Create, "a"});
        w.append(Record{RecordType::Note, "b"});
        EXPECT_GT(w.pending_bytes(), 0u);
        w.sync();
        EXPECT_EQ(w.pending_bytes(), 0u);
    }
    ReplayResult r = replay_wal(p);
    ASSERT_EQ(r.records.size(), 2u);
    EXPECT_EQ(r.records[1].payload, "b");
    EXPECT_FALSE(r.truncated_tail);
    fs::remove(p);
}

TEST(Wal, MissingFileIsEmptyLog) {
    std::string p = temp_path("missing");
    fs::remove(p);
    ReplayResult r = replay_wal(p);
    EXPECT_TRUE(r.records.empty());
}

TEST(Wal, TornTailIsTruncated) {
    std::string p = temp_path("torn");
    fs::remove(p);
    std::string good = encode_record(Record{RecordType::Create, "ok"});
    std::string torn = encode_record(Record{RecordType::Note, "lost"});
    {
        std::ofstream f(p, std::ios::binary);
        f << good << torn.substr(0, torn.size() - 2);  // simulate a crash mid-write
    }
    ReplayResult r = replay_wal(p);
    ASSERT_EQ(r.records.size(), 1u);
    EXPECT_TRUE(r.truncated_tail);
    EXPECT_EQ(r.valid_bytes, good.size());
    EXPECT_EQ(read_all(p).size(), good.size());  // file was actually cut back
    fs::remove(p);
}

TEST(Wal, CorruptionInTheMiddleThrows) {
    std::string p = temp_path("middle");
    fs::remove(p);
    std::string a = encode_record(Record{RecordType::Create, "one"});
    std::string b = encode_record(Record{RecordType::Create, "two"});
    a.back() ^= 0x01;  // damage the first record, then a valid one follows
    {
        std::ofstream f(p, std::ios::binary);
        f << a << b;
    }
    EXPECT_THROW(replay_wal(p), WalError);
    fs::remove(p);
}

namespace {
void write_file(const std::string& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << bytes;
}
}  // namespace

TEST(Wal, EmptyFileIsEmptyLog) {
    std::string p = temp_path("empty");
    write_file(p, "");
    ReplayResult r = replay_wal(p);
    EXPECT_TRUE(r.records.empty());
    EXPECT_FALSE(r.truncated_tail);
    fs::remove(p);
}

// A last record with every byte present but a bit flipped (the crash left stale data in its last
// page) is a torn tail too, as long as nothing valid follows it.
TEST(Wal, CorruptLastRecordIsTruncated) {
    std::string p = temp_path("corrupt_tail");
    std::string good = encode_record(Record{RecordType::Create, "ok"});
    std::string bad = encode_record(Record{RecordType::Create, "flipped"});
    bad.back() ^= 0x01;
    write_file(p, good + bad);
    ReplayResult r = replay_wal(p);
    ASSERT_EQ(r.records.size(), 1u);
    EXPECT_TRUE(r.truncated_tail);
    EXPECT_EQ(read_all(p), good);
    fs::remove(p);
}

// Zeros after the last record: what a file can show after a power cut if its size was updated
// but the data blocks never were.
TEST(Wal, ZeroFilledTailIsTruncated) {
    std::string p = temp_path("zeros");
    std::string good = encode_record(Record{RecordType::Create, "ok"});
    write_file(p, good + std::string(4096, '\0'));
    ReplayResult r = replay_wal(p);
    ASSERT_EQ(r.records.size(), 1u);
    EXPECT_TRUE(r.truncated_tail);
    EXPECT_EQ(read_all(p), good);
    fs::remove(p);
}

// The case decode_record can't resolve alone: a length field damaged in the middle of the log
// so it points past the end of the file. Taken alone it looks like a torn write, but the records
// after it are intact, so replay must refuse instead of truncating them away.
TEST(Wal, DamagedLengthInTheMiddleThrows) {
    std::string p = temp_path("bad_len");
    std::string a = encode_record(Record{RecordType::Create, "one"});
    std::string b = encode_record(Record{RecordType::Create, "two"});
    std::string c = encode_record(Record{RecordType::Create, "three"});
    b[2] = 0x7f;  // len now claims ~8 MB
    write_file(p, a + b + c);
    EXPECT_THROW(replay_wal(p), WalError);
    EXPECT_EQ(read_all(p), a + b + c);  // refusing must not modify the file
    fs::remove(p);
}

// After a torn tail is cut off, a restarted server appends new records and the next replay sees
// old + new with nothing in between. This is the full crash-restart-crash cycle on one file.
TEST(Wal, AppendAfterTruncationReplaysCleanly) {
    std::string p = temp_path("cycle");
    std::string good = encode_record(Record{RecordType::Create, "before crash"});
    std::string torn = encode_record(Record{RecordType::Note, "never acked"});
    write_file(p, good + torn.substr(0, 5));
    ASSERT_TRUE(replay_wal(p).truncated_tail);
    {
        WalWriter w(p);
        w.append(Record{RecordType::Create, "after restart"});
        w.sync();
    }
    ReplayResult r = replay_wal(p);
    ASSERT_EQ(r.records.size(), 2u);
    EXPECT_EQ(r.records[0].payload, "before crash");
    EXPECT_EQ(r.records[1].payload, "after restart");
    EXPECT_FALSE(r.truncated_tail);
    fs::remove(p);
}
