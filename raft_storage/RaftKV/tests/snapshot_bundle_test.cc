#include "raftkv/raft/snapshot_bundle.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "raftkv/common/coding.h"
#include "raftkv/common/crc32.h"

namespace raftkv {
namespace {

namespace fs = std::filesystem;

class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftkv-snapshot-bundle-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TempDir() {
    std::error_code error;
    fs::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  std::string Path(const std::string& name) const {
    return path_ + "/" + name;
  }

 private:
  std::string path_;
};

void WriteFile(const fs::path& path, const std::string& data) {
  fs::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(output.is_open());
  output.write(data.data(), static_cast<std::streamsize>(data.size()));
  ASSERT_TRUE(output.good());
}

std::string ReadFile(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  EXPECT_TRUE(input.is_open());
  return std::string(
      std::istreambuf_iterator<char>(input),
      std::istreambuf_iterator<char>());
}

void AppendUint32(std::string* output, uint32_t value) {
  const size_t offset = output->size();
  output->resize(offset + sizeof(value));
  EncodeFixed32(output->data() + offset, value);
}

void AppendUint64(std::string* output, uint64_t value) {
  const size_t offset = output->size();
  output->resize(offset + sizeof(value));
  EncodeFixed64(output->data() + offset, value);
}

void AppendByte(std::string* output, uint8_t value) {
  output->push_back(static_cast<char>(value));
}

std::string MakeIncompressibleData(size_t size, uint32_t seed) {
  std::string data(size, '\0');
  uint32_t value = seed;
  for (size_t offset = 0; offset < size; offset += 4) {
    value = value * 1664525U + 1013904223U;
    const size_t count = std::min<size_t>(4, size - offset);
    for (size_t i = 0; i < count; ++i) {
      data[offset + i] =
          static_cast<char>((value >> (8U * i)) & 0xFFU);
    }
  }
  return data;
}

struct V2RawBundleLayout {
  size_t chunk_count_offset = 0;
  std::vector<size_t> chunk_header_offsets;
  std::vector<size_t> payload_offsets;
  size_t file_crc_offset = 0;
  size_t footer_offset = 0;
};

std::string BuildRawV2Bundle(const std::string& path,
                             const std::string& content,
                             V2RawBundleLayout* layout) {
  constexpr size_t kChunkSize = 64 * 1024;
  std::string bundle;
  bundle.append("RFTSNP01", 8);
  AppendUint32(&bundle, 2);
  AppendUint32(&bundle, 1);
  AppendUint32(&bundle, static_cast<uint32_t>(path.size()));
  bundle.append(path);
  AppendUint64(&bundle, content.size());
  layout->chunk_count_offset = bundle.size();
  AppendUint32(
      &bundle,
      content.empty()
          ? 0U
          : static_cast<uint32_t>(
                (content.size() - 1) / kChunkSize + 1));
  uint32_t file_crc = 0;
  for (size_t offset = 0; offset < content.size();) {
    const size_t length =
        std::min<size_t>(kChunkSize, content.size() - offset);
    const std::string chunk = content.substr(offset, length);
    layout->chunk_header_offsets.push_back(bundle.size());
    AppendByte(&bundle, 0);
    AppendUint32(&bundle, static_cast<uint32_t>(length));
    AppendUint32(&bundle, static_cast<uint32_t>(length));
    layout->payload_offsets.push_back(bundle.size());
    bundle.append(chunk);
    AppendUint32(&bundle, Crc32c(chunk));
    file_crc = Crc32cExtend(file_crc, chunk);
    offset += length;
  }
  layout->file_crc_offset = bundle.size();
  AppendUint32(&bundle, file_crc);
  layout->footer_offset = bundle.size();
  bundle.append("RFTSEND1", 8);
  return bundle;
}

TEST(SnapshotBundleTest, RoundTripsNestedBinaryFiles) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  fs::create_directories(source / "nested" / "deeper");
  WriteFile(source / "empty", "");
  WriteFile(source / "binary.bin", std::string("\0a\xffz", 4));
  WriteFile(
      source / "nested" / "deeper" / "data.txt",
      "snapshot-data");

  const std::string bundle = directory.Path("snapshot.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), bundle).ok());
  uint64_t size = 0;
  ASSERT_TRUE(ValidateSnapshotBundle(bundle, &size).ok());
  EXPECT_EQ(size, fs::file_size(bundle));

  const fs::path destination = directory.Path("restored");
  ASSERT_TRUE(
      UnpackSnapshotDirectory(bundle, destination.string()).ok());
  EXPECT_EQ(ReadFile(destination / "empty"), "");
  EXPECT_EQ(
      ReadFile(destination / "binary.bin"),
      std::string("\0a\xffz", 4));
  EXPECT_EQ(
      ReadFile(destination / "nested" / "deeper" / "data.txt"),
      "snapshot-data");
}

TEST(SnapshotBundleTest, ProducesDeterministicOrdering) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  WriteFile(source / "z", "last");
  WriteFile(source / "a", "first");
  WriteFile(source / "m", "middle");

  const std::string first = directory.Path("first.bundle");
  const std::string second = directory.Path("second.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), first).ok());
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), second).ok());
  EXPECT_EQ(ReadFile(first), ReadFile(second));
}

TEST(SnapshotBundleTest, EmptyDirectoryRoundTrips) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  fs::create_directories(source);
  const std::string bundle = directory.Path("snapshot.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), bundle).ok());

  const fs::path destination = directory.Path("restored");
  ASSERT_TRUE(
      UnpackSnapshotDirectory(bundle, destination.string()).ok());
  EXPECT_TRUE(fs::is_empty(destination));
}

TEST(SnapshotBundleTest, DetectsTruncationAndChecksumCorruption) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  WriteFile(source / "state", "checksum-me");
  const std::string original = directory.Path("original.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), original).ok());

  const std::string truncated = directory.Path("truncated.bundle");
  std::string bytes = ReadFile(original);
  ASSERT_FALSE(bytes.empty());
  bytes.pop_back();
  WriteFile(truncated, bytes);
  uint64_t size = 0;
  EXPECT_EQ(
      ValidateSnapshotBundle(truncated, &size).code(),
      Code::kCorruption);

  const std::string corrupted = directory.Path("corrupted.bundle");
  bytes = ReadFile(original);
  ASSERT_GT(bytes.size(), 40U);
  bytes[40] ^= 0x5A;
  WriteFile(corrupted, bytes);
  EXPECT_EQ(
      ValidateSnapshotBundle(corrupted, &size).code(),
      Code::kCorruption);

  const fs::path destination = directory.Path("failed-restore");
  EXPECT_FALSE(UnpackSnapshotDirectory(
                   corrupted, destination.string())
                   .ok());
  EXPECT_FALSE(fs::exists(destination));
}

TEST(SnapshotBundleTest, RejectsUnsafeRelativePath) {
  TempDir directory;
  std::string bundle;
  bundle.append("RFTSNP01", 8);
  AppendUint32(&bundle, 1);
  AppendUint32(&bundle, 1);
  const std::string path = "../escape";
  AppendUint32(&bundle, static_cast<uint32_t>(path.size()));
  bundle.append(path);
  AppendUint64(&bundle, 0);
  AppendUint32(&bundle, 0);
  bundle.append("RFTSEND1", 8);

  const std::string bundle_path = directory.Path("unsafe.bundle");
  WriteFile(bundle_path, bundle);
  uint64_t size = 0;
  EXPECT_EQ(
      ValidateSnapshotBundle(bundle_path, &size).code(),
      Code::kCorruption);
}

TEST(SnapshotBundleTest, RejectsSymbolicLinks) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  fs::create_directories(source);
  WriteFile(directory.Path("outside"), "secret");
  std::error_code error;
  fs::create_symlink(
      directory.Path("outside"), source / "link", error);
  ASSERT_FALSE(error);

  const std::string bundle = directory.Path("snapshot.bundle");
  EXPECT_EQ(
      PackSnapshotDirectory(source.string(), bundle).code(),
      Code::kInvalidArgument);
}

TEST(SnapshotBundleTest, CompressesAndFallsBackForIncompressible) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  std::string repetitive;
  repetitive.reserve(256 * 1024);
  const std::string pattern = "0123456789abcdef";
  while (repetitive.size() < 256 * 1024) {
    repetitive.append(pattern);
  }
  repetitive.resize(256 * 1024);
  WriteFile(source / "repetitive.dat", repetitive);

  SnapshotBundleOptions options;
  options.enable_compression = true;
  const std::string compressed = directory.Path("compressed.bundle");
  ASSERT_TRUE(
      PackSnapshotDirectory(source.string(), compressed, options).ok());
  options.enable_compression = false;
  const std::string uncompressed = directory.Path("uncompressed.bundle");
  ASSERT_TRUE(
      PackSnapshotDirectory(source.string(), uncompressed, options).ok());

  uint64_t compressed_size = 0;
  uint64_t uncompressed_size = 0;
  ASSERT_TRUE(
      ValidateSnapshotBundle(compressed, &compressed_size).ok());
  ASSERT_TRUE(
      ValidateSnapshotBundle(uncompressed, &uncompressed_size).ok());
  EXPECT_LT(compressed_size, uncompressed_size / 4);
  RecordProperty("compressed_size", static_cast<int>(compressed_size));
  RecordProperty(
      "uncompressed_size", static_cast<int>(uncompressed_size));
  RecordProperty(
      "compression_ratio",
      std::to_string(
          static_cast<double>(uncompressed_size) /
          static_cast<double>(compressed_size)));

  const fs::path restored_compressed =
      directory.Path("restored-compressed");
  ASSERT_TRUE(
      UnpackSnapshotDirectory(compressed, restored_compressed.string())
          .ok());
  EXPECT_EQ(
      ReadFile(restored_compressed / "repetitive.dat"), repetitive);
  const fs::path restored_uncompressed =
      directory.Path("restored-uncompressed");
  ASSERT_TRUE(
      UnpackSnapshotDirectory(uncompressed, restored_uncompressed.string())
          .ok());
  EXPECT_EQ(
      ReadFile(restored_uncompressed / "repetitive.dat"), repetitive);

  const fs::path random_source = directory.Path("random-source");
  const std::string random_data =
      MakeIncompressibleData(128 * 1024, 0x12345678U);
  WriteFile(random_source / "random.bin", random_data);
  options.enable_compression = true;
  const std::string random_compressed =
      directory.Path("random-compressed.bundle");
  ASSERT_TRUE(
      PackSnapshotDirectory(random_source.string(), random_compressed,
                            options).ok());
  options.enable_compression = false;
  const std::string random_plain = directory.Path("random-plain.bundle");
  ASSERT_TRUE(
      PackSnapshotDirectory(random_source.string(), random_plain,
                            options).ok());
  EXPECT_EQ(fs::file_size(random_compressed), fs::file_size(random_plain));
  uint64_t random_size = 0;
  ASSERT_TRUE(
      ValidateSnapshotBundle(random_compressed, &random_size).ok());
  const fs::path restored_random = directory.Path("restored-random");
  ASSERT_TRUE(
      UnpackSnapshotDirectory(random_compressed, restored_random.string())
          .ok());
  EXPECT_EQ(ReadFile(restored_random / "random.bin"), random_data);
}

TEST(SnapshotBundleTest, StreamsLargeMultiMegabyteSnapshot) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  std::string large_a;
  large_a.reserve(2 * 1024 * 1024);
  while (large_a.size() < 2 * 1024 * 1024) {
    large_a.append("large-pattern-0123456789");
  }
  large_a.resize(2 * 1024 * 1024);
  const std::string large_b =
      MakeIncompressibleData(1536 * 1024, 0x9E3779B9U);
  const std::string large_c =
      MakeIncompressibleData(512 * 1024 + 1024, 0xCAFEBABEU);
  WriteFile(source / "a.bin", large_a);
  WriteFile(source / "nested" / "b.bin", large_b);
  WriteFile(source / "nested" / "deeper" / "c.bin", large_c);

  const std::string bundle = directory.Path("large.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), bundle).ok());

  std::ifstream header_input(bundle, std::ios::binary);
  ASSERT_TRUE(header_input.is_open());
  std::string header(12, '\0');
  header_input.read(header.data(), static_cast<std::streamsize>(header.size()));
  ASSERT_EQ(header.size(), 12U);
  EXPECT_EQ(header.substr(0, 8), "RFTSNP01");
  EXPECT_EQ(DecodeFixed32(header.data() + 8), 2U);

  uint64_t size = 0;
  ASSERT_TRUE(ValidateSnapshotBundle(bundle, &size).ok());
  EXPECT_EQ(size, fs::file_size(bundle));

  const fs::path destination = directory.Path("restored");
  ASSERT_TRUE(
      UnpackSnapshotDirectory(bundle, destination.string()).ok());
  EXPECT_EQ(ReadFile(destination / "a.bin"), large_a);
  EXPECT_EQ(ReadFile(destination / "nested" / "b.bin"), large_b);
  EXPECT_EQ(
      ReadFile(destination / "nested" / "deeper" / "c.bin"), large_c);
}

TEST(SnapshotBundleTest, RejectsV2CorruptionAndDecompressionBombs) {
  TempDir directory;
  const std::string content = MakeIncompressibleData(4096, 0xA5A5A5A5U);
  V2RawBundleLayout layout;
  const std::string valid = BuildRawV2Bundle("state", content, &layout);
  const std::string valid_path = directory.Path("valid.bundle");
  WriteFile(valid_path, valid);
  uint64_t size = 0;
  ASSERT_TRUE(ValidateSnapshotBundle(valid_path, &size).ok());
  ASSERT_EQ(size, valid.size());

  const auto expect_rejected = [&](const std::string& name,
                                   const std::string& bytes) {
    const std::string path = directory.Path(name);
    WriteFile(path, bytes);
    uint64_t out_size = 0;
    EXPECT_EQ(
        ValidateSnapshotBundle(path, &out_size).code(),
        Code::kCorruption)
        << name;
    const fs::path destination = directory.Path(name + ".out");
    EXPECT_EQ(
        UnpackSnapshotDirectory(path, destination.string()).code(),
        Code::kCorruption)
        << name;
    EXPECT_FALSE(fs::exists(destination)) << name;
  };

  std::string corrupted = valid;
  ASSERT_LT(layout.payload_offsets[0], corrupted.size());
  corrupted[layout.payload_offsets[0]] ^= 0x01;
  expect_rejected("payload-flip.bundle", corrupted);

  corrupted = valid;
  corrupted[layout.file_crc_offset] ^= 0x01;
  expect_rejected("file-crc-flip.bundle", corrupted);

  corrupted = valid;
  corrupted[layout.footer_offset] ^= 0x01;
  expect_rejected("footer-flip.bundle", corrupted);

  for (uint32_t bad_raw :
       {64U * 1024U + 1U, std::numeric_limits<uint32_t>::max()}) {
    corrupted = valid;
    EncodeFixed32(
        corrupted.data() + layout.chunk_header_offsets[0] + 1, bad_raw);
    expect_rejected("raw-size-" + std::to_string(bad_raw) + ".bundle",
                    corrupted);
  }

  for (uint32_t bad_stored :
       {static_cast<uint32_t>(content.size()),
        static_cast<uint32_t>(content.size()) + 1U}) {
    corrupted = valid;
    corrupted[layout.chunk_header_offsets[0]] = 1;
    EncodeFixed32(
        corrupted.data() + layout.chunk_header_offsets[0] + 5,
        bad_stored);
    expect_rejected(
        "stored-size-" + std::to_string(bad_stored) + ".bundle",
        corrupted);
  }

  std::string garbage_chunk;
  garbage_chunk.append("RFTSNP01", 8);
  AppendUint32(&garbage_chunk, 2);
  AppendUint32(&garbage_chunk, 1);
  AppendUint32(&garbage_chunk, 5);
  garbage_chunk.append("state");
  AppendUint64(&garbage_chunk, 1024);
  AppendUint32(&garbage_chunk, 1);
  AppendByte(&garbage_chunk, 1);
  AppendUint32(&garbage_chunk, 1024);
  AppendUint32(&garbage_chunk, 1);
  const std::string stored(1, '\0');
  garbage_chunk.append(stored);
  AppendUint32(&garbage_chunk, Crc32c(stored));
  AppendUint32(&garbage_chunk, 0);
  garbage_chunk.append("RFTSEND1", 8);
  expect_rejected("decompress-garbage.bundle", garbage_chunk);

  for (uint32_t bad_count : {0U, 2U}) {
    corrupted = valid;
    EncodeFixed32(
        corrupted.data() + layout.chunk_count_offset, bad_count);
    expect_rejected(
        "chunk-count-" + std::to_string(bad_count) + ".bundle",
        corrupted);
  }

  corrupted = valid;
  corrupted.push_back('x');
  expect_rejected("trailing.bundle", corrupted);

  const fs::path empty_destination = directory.Path("empty-dest");
  fs::create_directories(empty_destination);
  corrupted = valid;
  corrupted[layout.payload_offsets[0]] ^= 0x01;
  const std::string bad_path = directory.Path("existing-flip.bundle");
  WriteFile(bad_path, corrupted);
  EXPECT_EQ(
      UnpackSnapshotDirectory(bad_path, empty_destination.string()).code(),
      Code::kCorruption);
  EXPECT_TRUE(fs::is_directory(empty_destination));
  EXPECT_TRUE(fs::is_empty(empty_destination));
}

TEST(SnapshotBundleTest, ReadsLegacyV1Bundle) {
  TempDir directory;
  const std::string alpha = "legacy-alpha";
  const std::string beta("\0\x01\x02legacy-beta", 14);
  std::string bundle;
  bundle.append("RFTSNP01", 8);
  AppendUint32(&bundle, 1);
  AppendUint32(&bundle, 2);
  const auto append_v1_file = [&](const std::string& path,
                                  const std::string& data) {
    AppendUint32(&bundle, static_cast<uint32_t>(path.size()));
    bundle.append(path);
    AppendUint64(&bundle, data.size());
    AppendUint32(&bundle, Crc32(data.data(), data.size()));
    bundle.append(data);
  };
  append_v1_file("alpha.txt", alpha);
  append_v1_file("nested/beta.bin", beta);
  bundle.append("RFTSEND1", 8);

  const std::string bundle_path = directory.Path("v1.bundle");
  WriteFile(bundle_path, bundle);
  uint64_t size = 0;
  ASSERT_TRUE(ValidateSnapshotBundle(bundle_path, &size).ok());
  EXPECT_EQ(size, bundle.size());

  const fs::path destination = directory.Path("v1-restored");
  ASSERT_TRUE(
      UnpackSnapshotDirectory(bundle_path, destination.string()).ok());
  EXPECT_EQ(ReadFile(destination / "alpha.txt"), alpha);
  EXPECT_EQ(ReadFile(destination / "nested" / "beta.bin"), beta);
}

TEST(SnapshotBundleTest, RejectsNonEmptyDestinationAndPreservesIt) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  WriteFile(source / "state", "fresh-state");
  const std::string bundle = directory.Path("snapshot.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), bundle).ok());

  const fs::path destination = directory.Path("existing");
  WriteFile(destination / "keep.txt", "keep-me");
  EXPECT_EQ(
      UnpackSnapshotDirectory(bundle, destination.string()).code(),
      Code::kInvalidArgument);
  EXPECT_EQ(ReadFile(destination / "keep.txt"), "keep-me");
  EXPECT_FALSE(fs::exists(destination / "state"));

  V2RawBundleLayout layout;
  std::string bad =
      BuildRawV2Bundle("state", std::string(1024, 'a'), &layout);
  bad[layout.payload_offsets[0]] ^= 0x01;
  const std::string bad_path = directory.Path("bad.bundle");
  WriteFile(bad_path, bad);
  EXPECT_EQ(
      UnpackSnapshotDirectory(bad_path, destination.string()).code(),
      Code::kInvalidArgument);
  EXPECT_EQ(ReadFile(destination / "keep.txt"), "keep-me");
  EXPECT_FALSE(fs::exists(destination / "state"));
}

TEST(SnapshotBundleTest, AcceptsTrailingSlashAndEmptyDestination) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  WriteFile(source / "nested" / "data.txt", "slash-data");
  const std::string bundle = directory.Path("snapshot.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), bundle).ok());

  const std::string trailing_slash = directory.Path("restored") + "/";
  ASSERT_TRUE(
      UnpackSnapshotDirectory(bundle, trailing_slash).ok());
  EXPECT_EQ(
      ReadFile(fs::path(directory.Path("restored")) / "nested" /
               "data.txt"),
      "slash-data");

  const fs::path empty_destination = directory.Path("empty-restored");
  fs::create_directories(empty_destination);
  ASSERT_TRUE(
      UnpackSnapshotDirectory(bundle, empty_destination.string()).ok());
  EXPECT_EQ(
      ReadFile(empty_destination / "nested" / "data.txt"),
      "slash-data");
}

TEST(SnapshotBundleTest, RejectsInvalidChunkHeadersAndDuplicatePaths) {
  TempDir directory;
  const std::string content = MakeIncompressibleData(4096, 0x5A5A5A5AU);
  V2RawBundleLayout layout;
  const std::string valid = BuildRawV2Bundle("state", content, &layout);
  const uint32_t chunk_len = static_cast<uint32_t>(content.size());
  const auto expect_corruption = [&](const std::string& name,
                                     const std::string& bytes) {
    const std::string path = directory.Path(name);
    WriteFile(path, bytes);
    uint64_t out_size = 0;
    EXPECT_EQ(ValidateSnapshotBundle(path, &out_size).code(),
              Code::kCorruption)
        << name;
    EXPECT_EQ(
        UnpackSnapshotDirectory(path, directory.Path(name + ".out")).code(),
        Code::kCorruption)
        << name;
  };

  std::string corrupted = valid;
  EncodeFixed32(
      corrupted.data() + layout.chunk_header_offsets[0] + 1, 0);
  expect_corruption("raw-size-zero.bundle", corrupted);

  corrupted = valid;
  corrupted[layout.chunk_header_offsets[0]] = 2;
  expect_corruption("codec-two.bundle", corrupted);

  corrupted = valid;
  EncodeFixed32(
      corrupted.data() + layout.chunk_header_offsets[0] + 5,
      chunk_len - 1);
  expect_corruption("stored-size-mismatch.bundle", corrupted);

  corrupted = valid;
  corrupted[layout.chunk_header_offsets[0]] = 1;
  EncodeFixed32(
      corrupted.data() + layout.chunk_header_offsets[0] + 5, 0);
  expect_corruption("compressed-stored-zero.bundle", corrupted);

  std::string duplicate;
  duplicate.append("RFTSNP01", 8);
  AppendUint32(&duplicate, 2);
  AppendUint32(&duplicate, 2);
  const auto append_entry = [&](const std::string& payload) {
    AppendUint32(&duplicate, 4);
    duplicate.append("dup1");
    AppendUint64(&duplicate, payload.size());
    AppendUint32(&duplicate, 1);
    AppendByte(&duplicate, 0);
    AppendUint32(&duplicate, static_cast<uint32_t>(payload.size()));
    AppendUint32(&duplicate, static_cast<uint32_t>(payload.size()));
    duplicate.append(payload);
    AppendUint32(&duplicate, Crc32c(payload));
    AppendUint32(&duplicate, Crc32c(payload));
  };
  append_entry("aaaa");
  append_entry("bbbb");
  duplicate.append("RFTSEND1", 8);
  expect_corruption("duplicate-path.bundle", duplicate);
}

TEST(SnapshotBundleTest, RejectsRootDotAndSymlinkDestinations) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  WriteFile(source / "state", "data");
  const std::string bundle = directory.Path("snapshot.bundle");
  ASSERT_TRUE(PackSnapshotDirectory(source.string(), bundle).ok());

  EXPECT_EQ(
      UnpackSnapshotDirectory(bundle, "/").code(),
      Code::kInvalidArgument);
  EXPECT_EQ(
      UnpackSnapshotDirectory(bundle, directory.Path("restored") + "/.")
          .code(),
      Code::kInvalidArgument);
  EXPECT_EQ(
      UnpackSnapshotDirectory(bundle, directory.Path("restored") + "/..")
          .code(),
      Code::kInvalidArgument);

  const fs::path real_dir = directory.Path("real-dest");
  fs::create_directories(real_dir);
  const fs::path link = directory.Path("link-dest");
  fs::create_symlink(real_dir, link);
  EXPECT_EQ(
      UnpackSnapshotDirectory(bundle, link.string()).code(),
      Code::kInvalidArgument);
  EXPECT_TRUE(fs::is_empty(real_dir));
}

TEST(SnapshotBundleTest, RejectsCorruptedCompressedChunk) {
  TempDir directory;
  const fs::path source = directory.Path("source");
  const std::string content(64 * 1024, 'z');
  WriteFile(source / "data.bin", content);
  SnapshotBundleOptions options;
  options.enable_compression = true;
  const std::string bundle_path = directory.Path("compressed.bundle");
  ASSERT_TRUE(
      PackSnapshotDirectory(source.string(), bundle_path, options).ok());
  std::string bytes = ReadFile(bundle_path);
  const size_t codec_offset = 8 + 4 + 4 + 4 + std::string("data.bin").size() +
                              8 + 4;
  const size_t payload_offset = codec_offset + 1 + 4 + 4;
  ASSERT_LT(payload_offset, bytes.size());
  ASSERT_EQ(static_cast<uint8_t>(bytes[codec_offset]), 1);
  bytes[payload_offset] ^= 0x01;
  const std::string corrupted = directory.Path("flipped.bundle");
  WriteFile(corrupted, bytes);
  uint64_t out_size = 0;
  EXPECT_EQ(
      ValidateSnapshotBundle(corrupted, &out_size).code(),
      Code::kCorruption);
  EXPECT_EQ(
      UnpackSnapshotDirectory(corrupted, directory.Path("out")).code(),
      Code::kCorruption);
}

}  // namespace
}  // namespace raftkv
