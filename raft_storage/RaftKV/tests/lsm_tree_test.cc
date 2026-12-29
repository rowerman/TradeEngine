#include "raftkv/storage/lsm_tree.h"

#include "raftkv/storage/ts_block.h"
#include "raftkv/storage/ts_key_codec.h"
#include "raftkv/storage/version_set.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace raftkv {
namespace {

class TempDir {
 public:
  TempDir() {
    char pattern[] = "/tmp/raftkv-lsm-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (created == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path_ = created;
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  std::string Path(const std::string& name) const {
    return path_ + "/" + name;
  }

 private:
  std::string path_;
};

std::string KeyFor(int value) {
  const std::string digits = std::to_string(value);
  return "key-" + std::string(4 - digits.size(), '0') + digits;
}


std::string MakeTsKey(uint32_t symbol_id, uint64_t ts_ns,
                      uint64_t seq = 0) {
  return EncodeTsKey(TsKey{symbol_id, ts_ns, seq});
}

std::string MakeTsPrefixTimeBound(uint32_t symbol_id,
                                  uint64_t ts_ns) {
  std::string key = MakeTsKey(symbol_id, ts_ns, 0);
  key.resize(kDefaultTsKeyPrefix.size() + 12);
  return key;
}

LSMTreeReadStats StatsDelta(const LSMTreeReadStats& before,
                            const LSMTreeReadStats& after) {
  LSMTreeReadStats delta;
  delta.files_scanned =
      after.files_scanned - before.files_scanned;
  delta.files_pruned_by_key =
      after.files_pruned_by_key - before.files_pruned_by_key;
  delta.files_pruned_by_time =
      after.files_pruned_by_time - before.files_pruned_by_time;
  return delta;
}

size_t SSTFileCount(const std::string& directory) {
  size_t count = 0;
  std::error_code error;
  for (const auto& entry :
       std::filesystem::directory_iterator(directory, error)) {
    if (error) {
      break;
    }
    if (entry.is_regular_file() &&
        entry.path().extension() == ".sst") {
      ++count;
    }
  }
  return count;
}

TEST(LSMTreeTest, SupportsPutGetDeleteAndOutputContracts) {
  TempDir directory;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(LSMTree::Open(directory.Path("db"), &tree).ok());

  ASSERT_TRUE(tree->Put("a", "value-a").ok());
  ASSERT_TRUE(tree->Put("b", "").ok());
  std::string value;
  ASSERT_TRUE(tree->Get("a", &value).ok());
  EXPECT_EQ(value, "value-a");
  ASSERT_TRUE(tree->Get("b", &value).ok());
  EXPECT_TRUE(value.empty());

  value = "unchanged";
  EXPECT_EQ(tree->Get("missing", &value).code(),
            Code::kNotFound);
  EXPECT_EQ(value, "unchanged");
  EXPECT_EQ(tree->Get("a", nullptr).code(),
            Code::kInvalidArgument);

  ASSERT_TRUE(tree->Delete("a").ok());
  value = "unchanged";
  EXPECT_EQ(tree->Get("a", &value).code(),
            Code::kNotFound);
  EXPECT_EQ(value, "unchanged");

  const std::string binary_key("bin\0key", 7);
  const std::string binary_value("bin\0value", 9);
  ASSERT_TRUE(tree->Put(binary_key, binary_value).ok());
  ASSERT_TRUE(tree->Get(binary_key, &value).ok());
  EXPECT_EQ(value, binary_value);
}

TEST(LSMTreeTest, RecoversUnflushedWritesFromWal) {
  TempDir directory;
  const std::string path = directory.Path("db");
  {
    std::unique_ptr<LSMTree> tree;
    ASSERT_TRUE(LSMTree::Open(path, &tree).ok());
    ASSERT_TRUE(tree->Put("a", "value-a").ok());
    ASSERT_TRUE(tree->Put("b", "value-b").ok());
    ASSERT_TRUE(tree->Delete("b").ok());
  }

  std::unique_ptr<LSMTree> reopened;
  ASSERT_TRUE(LSMTree::Open(path, &reopened).ok());
  std::string value;
  ASSERT_TRUE(reopened->Get("a", &value).ok());
  EXPECT_EQ(value, "value-a");
  EXPECT_EQ(reopened->Get("b", &value).code(),
            Code::kNotFound);
  ASSERT_TRUE(reopened->Put("c", "value-c").ok());
  ASSERT_TRUE(reopened->Get("c", &value).ok());
  EXPECT_EQ(value, "value-c");
}

TEST(LSMTreeTest, ScansAcrossMemTablesAndCompactedFiles) {
  TempDir directory;
  LSMTOptions options;
  options.memtable_size_limit = 128;
  options.max_immutable_memtables = 2;

  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());
  const std::string padding(128, 'x');
  for (int i = 0; i < 24; ++i) {
    ASSERT_TRUE(
        tree->Put(KeyFor(i), padding + std::to_string(i)).ok());
  }
  for (int i = 3; i < 24; i += 4) {
    ASSERT_TRUE(tree->Delete(KeyFor(i)).ok());
  }

  std::vector<std::pair<std::string, std::string>> rows;
  ASSERT_TRUE(
      tree->Scan(KeyFor(2), KeyFor(16), 5, &rows).ok());
  ASSERT_EQ(rows.size(), 5U);
  EXPECT_EQ(rows[0].first, KeyFor(2));
  EXPECT_EQ(rows[1].first, KeyFor(4));
  EXPECT_EQ(rows[2].first, KeyFor(5));
  EXPECT_EQ(rows[3].first, KeyFor(6));
  EXPECT_EQ(rows[4].first, KeyFor(8));

  ASSERT_TRUE(
      tree->Scan(KeyFor(0), KeyFor(100), 100, &rows).ok());
  int expected_visible = 0;
  for (int i = 0; i < 24; ++i) {
    if (i < 3 || (i - 3) % 4 != 0) {
      ++expected_visible;
    }
  }
  EXPECT_EQ(rows.size(), static_cast<size_t>(expected_visible));

  ASSERT_TRUE(
      tree->Scan(KeyFor(20), "", 100, &rows).ok());
  ASSERT_EQ(rows.size(), 3U);
  EXPECT_EQ(rows[0].first, KeyFor(20));
  EXPECT_EQ(rows[1].first, KeyFor(21));
  EXPECT_EQ(rows[2].first, KeyFor(22));

  std::vector<std::pair<std::string, std::string>> unchanged =
      {{"unchanged", "unchanged"}};
  EXPECT_EQ(
      tree->Scan(KeyFor(5), KeyFor(5), 10, &unchanged).code(),
      Code::kInvalidArgument);
  ASSERT_EQ(unchanged.size(), 1U);
  EXPECT_EQ(unchanged[0].first, "unchanged");

  ASSERT_TRUE(
      tree->Scan(KeyFor(0), KeyFor(10), 0, &rows).ok());
  EXPECT_TRUE(rows.empty());
}

TEST(LSMTreeTest, CheckpointUsesHardLinksAndRestoreRollsBackData) {
  TempDir directory;
  const std::string db_path = directory.Path("db");
  const std::string checkpoint_path =
      directory.Path("nested/checkpoint");
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(LSMTree::Open(db_path, &tree).ok());
  ASSERT_TRUE(tree->Put("a", "old-a").ok());
  ASSERT_TRUE(tree->Put("b", "value-b").ok());
  ASSERT_TRUE(tree->CreateCheckpoint(checkpoint_path).ok());

  struct stat source_stat {};
  struct stat checkpoint_stat {};
  ASSERT_EQ(::stat(
                (db_path + "/CURRENT").c_str(), &source_stat),
            0);
  ASSERT_EQ(::stat(
                (checkpoint_path + "/CURRENT").c_str(),
                &checkpoint_stat),
            0);
  EXPECT_EQ(source_stat.st_ino, checkpoint_stat.st_ino);

  ASSERT_TRUE(tree->Put("a", "new-a").ok());
  ASSERT_TRUE(tree->Put("c", "value-c").ok());
  ASSERT_TRUE(tree->RestoreFromCheckpoint(checkpoint_path).ok());
  EXPECT_FALSE(std::filesystem::exists(checkpoint_path));

  std::string value;
  ASSERT_TRUE(tree->Get("a", &value).ok());
  EXPECT_EQ(value, "old-a");
  ASSERT_TRUE(tree->Get("b", &value).ok());
  EXPECT_EQ(value, "value-b");
  EXPECT_EQ(tree->Get("c", &value).code(),
            Code::kNotFound);

  ASSERT_TRUE(tree->Put("d", "value-d").ok());
  ASSERT_TRUE(tree->Get("d", &value).ok());
  EXPECT_EQ(value, "value-d");
}

TEST(LSMTreeTest, RejectsInvalidCheckpointAndRestorePaths) {
  TempDir directory;
  const std::string db_path = directory.Path("db");
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(LSMTree::Open(db_path, &tree).ok());
  ASSERT_TRUE(tree->Put("a", "value-a").ok());

  const std::string existing = directory.Path("existing");
  ASSERT_TRUE(std::filesystem::create_directory(existing));
  EXPECT_EQ(tree->CreateCheckpoint(existing).code(),
            Code::kInvalidArgument);
  EXPECT_EQ(
      tree->RestoreFromCheckpoint(
          directory.Path("missing")).code(),
      Code::kInvalidArgument);

  std::string value;
  ASSERT_TRUE(tree->Get("a", &value).ok());
  EXPECT_EQ(value, "value-a");
}

TEST(LSMTreeTest, SupportsConcurrentReadersAndWriters) {
  TempDir directory;
  LSMTOptions options;
  options.memtable_size_limit = 512;
  options.max_immutable_memtables = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());

  constexpr int kThreads = 4;
  constexpr int kKeysPerThread = 100;
  std::atomic<int> failures{0};
  std::vector<std::thread> workers;
  for (int thread = 0; thread < kThreads; ++thread) {
    workers.emplace_back([&, thread] {
      for (int i = 0; i < kKeysPerThread; ++i) {
        const std::string key =
            "thread-" + std::to_string(thread) + "-" +
            std::to_string(i);
        if (!tree->Put(key, std::string(80, 'v')).ok()) {
          ++failures;
        }
        std::string value;
        const Status status = tree->Get(key, &value);
        if (!status.ok() || value.size() != 80) {
          ++failures;
        }
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  workers.clear();
  EXPECT_EQ(failures.load(), 0);

  std::vector<std::pair<std::string, std::string>> rows;
  ASSERT_TRUE(tree->Scan("thread-", "thread~", 1000, &rows).ok());
  EXPECT_EQ(rows.size(), kThreads * kKeysPerThread);
  for (int i = 0; i < kThreads; ++i) {
    workers.emplace_back([&, i] {
      for (int j = 0; j < kKeysPerThread; ++j) {
        const std::string key =
            "reader-" + std::to_string(i) + "-" +
            std::to_string(j);
        if (!tree->Put(key, "reader-value").ok()) {
          ++failures;
        }
        std::string value;
        if (!tree->Get(key, &value).ok() ||
            value != "reader-value") {
          ++failures;
        }
      }
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  EXPECT_EQ(failures.load(), 0);
}

TEST(LSMTreeTest, RuntimeBloomSwitchDoesNotChangeLookupSemantics) {
  TempDir directory;
  LSMTOptions options;
  options.memtable_size_limit = 512;
  options.enable_bloom_filter = false;
  options.sstable_block_size = 128;

  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(
        tree->Put(KeyFor(i), "value-" + std::to_string(i)).ok());
  }
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("checkpoint")).ok());

  std::string value;
  ASSERT_TRUE(tree->Get(KeyFor(42), &value).ok());
  EXPECT_EQ(value, "value-42");
  EXPECT_EQ(
      tree->Get("missing", &value).code(), Code::kNotFound);
  tree.reset();

  std::unique_ptr<LSMTree> reopened;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &reopened).ok());
  ASSERT_TRUE(reopened->Get(KeyFor(42), &value).ok());
  EXPECT_EQ(value, "value-42");
}

TEST(LSMTreeTest, PrunesSSTablesByKeyRange) {
  TempDir directory;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(LSMTree::Open(directory.Path("db"), &tree).ok());
  for (int i = 0; i < 12; ++i) {
    ASSERT_TRUE(
        tree->Put(KeyFor(i), "value-" + std::to_string(i)).ok());
    if (i == 3 || i == 7 || i == 11) {
      ASSERT_TRUE(
          tree->CreateCheckpoint(
              directory.Path("cp-" + std::to_string(i))).ok());
    }
  }

  std::string value;
  LSMTreeReadStats before = tree->ReadStats();
  ASSERT_TRUE(tree->Get(KeyFor(7), &value).ok());
  EXPECT_EQ(value, "value-7");
  LSMTreeReadStats delta =
      StatsDelta(before, tree->ReadStats());
  EXPECT_GT(delta.files_pruned_by_key, 0U);
  EXPECT_EQ(delta.files_scanned, 1U);

  // largest_key == key 的文件必须参与查找。
  before = tree->ReadStats();
  ASSERT_TRUE(tree->Get(KeyFor(3), &value).ok());
  EXPECT_EQ(value, "value-3");
  delta = StatsDelta(before, tree->ReadStats());
  EXPECT_EQ(delta.files_scanned, 1U);

  std::vector<std::pair<std::string, std::string>> rows;
  before = tree->ReadStats();
  ASSERT_TRUE(
      tree->Scan(KeyFor(3), KeyFor(8), 100, &rows).ok());
  delta = StatsDelta(before, tree->ReadStats());
  EXPECT_GT(delta.files_pruned_by_key, 0U);
  EXPECT_EQ(delta.files_pruned_by_time, 0U);
  // largest_key == start_key(3) 的文件被包含，smallest_key ==
  // end_key(8) 的文件被排除（半开区间）。
  ASSERT_EQ(rows.size(), 5U);
  for (int i = 0; i < 5; ++i) {
    EXPECT_EQ(rows[i].first, KeyFor(3 + i));
    EXPECT_EQ(rows[i].second,
              "value-" + std::to_string(3 + i));
  }
}

TEST(LSMTreeTest, RejectsUnsupportedSSTableFormatVersion) {
  TempDir directory;
  LSMTOptions options;
  options.sstable_format_version = 3;
  std::unique_ptr<LSMTree> tree;
  EXPECT_EQ(
      LSMTree::Open(directory.Path("db"), options, &tree).code(),
      Code::kInvalidArgument);
}

TEST(LSMTreeTest, PrunesByTimeForSingleSymbolScan) {
  TempDir directory;
  LSMTOptions options;
  options.sstable_format_version = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());
  // 文件键范围跨 sym=1..3，与 sym=2 的 Key 范围重叠。
  ASSERT_TRUE(
      tree->Put(MakeTsKey(1, 100, 0), "v1").ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(3, 200, 0), "v3").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp")).ok());

  std::vector<std::pair<std::string, std::string>> rows;
  const LSMTreeReadStats before = tree->ReadStats();
  ASSERT_TRUE(
      tree->Scan(MakeTsKey(2, 500, 0),
                 MakeTsKey(2, 600, 0), 10, &rows).ok());
  const LSMTreeReadStats delta =
      StatsDelta(before, tree->ReadStats());
  EXPECT_TRUE(rows.empty());
  EXPECT_GT(delta.files_pruned_by_time, 0U);
  EXPECT_EQ(delta.files_scanned, 0U);
}

TEST(LSMTreeTest, PrunesByUpperTimeBoundOnlyWhenExactOrZeroSeq) {
  TempDir directory;
  LSMTOptions options;
  options.sstable_format_version = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(1, 600, 0), "v1").ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(2, 600, 0), "v2").ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(3, 700, 0), "v3").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp")).ok());

  std::vector<std::pair<std::string, std::string>> rows;
  LSMTreeReadStats before = tree->ReadStats();
  ASSERT_TRUE(
      tree->Scan(MakeTsKey(2, 500, 0),
                 MakeTsPrefixTimeBound(2, 600), 10,
                 &rows).ok());
  LSMTreeReadStats delta =
      StatsDelta(before, tree->ReadStats());
  EXPECT_TRUE(rows.empty());
  EXPECT_GT(delta.files_pruned_by_time, 0U);
  EXPECT_EQ(delta.files_scanned, 0U);

  // 完整 TsKey 且 seq > 0 时不排除同 ts 的更小 seq。
  before = tree->ReadStats();
  ASSERT_TRUE(
      tree->Scan(MakeTsKey(2, 500, 0),
                 MakeTsKey(2, 600, 1), 10, &rows).ok());
  delta = StatsDelta(before, tree->ReadStats());
  EXPECT_EQ(delta.files_pruned_by_time, 0U);
  EXPECT_EQ(delta.files_scanned, 1U);
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0].first, MakeTsKey(2, 600, 0));
  EXPECT_EQ(rows[0].second, "v2");
}

TEST(LSMTreeTest, CrossSymbolScanDoesNotPruneByTime) {
  TempDir directory;
  LSMTOptions options;
  options.sstable_format_version = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(1, 5000, 0), "v5000").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp")).ok());

  std::vector<std::pair<std::string, std::string>> rows;
  const LSMTreeReadStats before = tree->ReadStats();
  ASSERT_TRUE(
      tree->Scan(MakeTsKey(1, 1000, 0),
                 MakeTsKey(2, 2000, 0), 10, &rows).ok());
  const LSMTreeReadStats delta =
      StatsDelta(before, tree->ReadStats());
  EXPECT_EQ(delta.files_pruned_by_time, 0U);
  EXPECT_EQ(delta.files_scanned, 1U);
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0].first, MakeTsKey(1, 5000, 0));
  EXPECT_EQ(rows[0].second, "v5000");
}

TEST(LSMTreeTest, V1SSTableNeverPrunedByTime) {
  TempDir directory;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(LSMTree::Open(directory.Path("db"), &tree).ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(1, 100, 0), "v1").ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(3, 200, 0), "v3").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp")).ok());

  std::vector<std::pair<std::string, std::string>> rows;
  const LSMTreeReadStats before = tree->ReadStats();
  ASSERT_TRUE(
      tree->Scan(MakeTsKey(2, 500, 0),
                 MakeTsKey(2, 600, 0), 10, &rows).ok());
  const LSMTreeReadStats delta =
      StatsDelta(before, tree->ReadStats());
  EXPECT_TRUE(rows.empty());
  EXPECT_EQ(delta.files_pruned_by_time, 0U);
  EXPECT_EQ(delta.files_scanned, 1U);
}

TEST(LSMTreeTest, PrunesByTimeInGet) {
  TempDir directory;
  LSMTOptions options;
  options.sstable_format_version = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(1, 100, 0), "v1").ok());
  ASSERT_TRUE(
      tree->Put(MakeTsKey(3, 200, 0), "v3").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp")).ok());

  std::string value;
  const LSMTreeReadStats before = tree->ReadStats();
  EXPECT_EQ(tree->Get(MakeTsKey(2, 500, 0), &value).code(),
            Code::kNotFound);
  const LSMTreeReadStats delta =
      StatsDelta(before, tree->ReadStats());
  EXPECT_GT(delta.files_pruned_by_time, 0U);
  EXPECT_EQ(delta.files_scanned, 0U);
}

TEST(LSMTreeTest,
     TtlEvictionDoesNotResurrectDeletedKeyAcrossReopen) {
  TempDir directory;
  LSMTOptions options;
  options.sstable_format_version = 2;
  options.ttl_ns = 100;
  const std::string db_path = directory.Path("db");
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(db_path, options, &tree).ok());

  const std::string deleted_key = MakeTsKey(1, 100, 0);
  const std::string live_key = MakeTsKey(1, 5000, 0);
  ASSERT_TRUE(tree->Put(deleted_key, "old").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp1")).ok());
  ASSERT_TRUE(tree->Put(live_key, "live").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp2")).ok());
  ASSERT_TRUE(tree->Put(MakeTsKey(1, 6000, 0), "live2").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp3")).ok());
  ASSERT_TRUE(tree->Put(MakeTsKey(1, 7000, 0), "live3").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp4")).ok());

  ASSERT_TRUE(tree->Delete(deleted_key).ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp5")).ok());

  const std::string expired_key = MakeTsKey(2, 50, 0);
  ASSERT_TRUE(tree->Put(expired_key, "expired").ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp-pre")).ok());
  const size_t sst_before =
      SSTFileCount(directory.Path("cp-pre"));

  // L0 过期 Tombstone 被 L1 未过期重叠文件阻塞，不得误删；
  // 无重叠活文件的过期 TS 文件应被 TTL 驱逐。
  ASSERT_TRUE(tree->AdvanceTtlWatermark(300).ok());
  ASSERT_TRUE(
      tree->CreateCheckpoint(directory.Path("cp-post")).ok());
  const size_t sst_after =
      SSTFileCount(directory.Path("cp-post"));
  EXPECT_LT(sst_after, sst_before);

  std::string value;
  EXPECT_EQ(
      tree->Get(MakeTsKey(2, 50, 0), &value).code(),
      Code::kNotFound);
  tree.reset();

  std::unique_ptr<LSMTree> reopened;
  ASSERT_TRUE(
      LSMTree::Open(db_path, options, &reopened).ok());
  EXPECT_EQ(reopened->Get(deleted_key, &value).code(),
            Code::kNotFound);
  ASSERT_TRUE(reopened->Get(live_key, &value).ok());
  EXPECT_EQ(value, "live");
  EXPECT_EQ(
      reopened->Get(expired_key, &value).code(),
      Code::kNotFound);

  ASSERT_TRUE(reopened->AdvanceTtlWatermark(300).ok());
  reopened.reset();

  std::unique_ptr<LSMTree> again;
  ASSERT_TRUE(
      LSMTree::Open(db_path, options, &again).ok());
  EXPECT_EQ(again->Get(deleted_key, &value).code(),
            Code::kNotFound);
  ASSERT_TRUE(again->Get(live_key, &value).ok());
  EXPECT_EQ(value, "live");
}

TEST(LSMTreeTest, RejectsInvalidTieredCompactionOptionsAndForwardsToL1) {
  {
    TempDir directory;
    LSMTOptions options;
    options.enable_tiered_compaction = true;
    options.cold_tier_min_level = 0;
    std::unique_ptr<LSMTree> tree;
    EXPECT_EQ(
        LSMTree::Open(directory.Path("db"), options, &tree).code(),
        Code::kInvalidArgument);
  }
  {
    TempDir directory;
    LSMTOptions options;
    options.enable_tiered_compaction = true;
    options.cold_tier_min_level = kNumLevels;
    std::unique_ptr<LSMTree> tree;
    EXPECT_EQ(
        LSMTree::Open(directory.Path("db"), options, &tree).code(),
        Code::kInvalidArgument);
  }
  {
    TempDir directory;
    LSMTOptions options;
    options.enable_tiered_compaction = true;
    options.cold_compression =
        BlockCompressionType::kTsColumnar;
    std::unique_ptr<LSMTree> tree;
    EXPECT_EQ(
        LSMTree::Open(directory.Path("db"), options, &tree).code(),
        Code::kInvalidArgument);
  }

  TempDir directory;
  const std::string db_path = directory.Path("db");
  LSMTOptions options;
  options.enable_tiered_compaction = true;
  options.cold_tier_min_level = 1;
  options.sstable_format_version = 2;
  options.cold_compression = BlockCompressionType::kMiniLz4;
  options.cold_enable_ts_columnar = true;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(db_path, options, &tree).ok());

  std::vector<std::pair<std::string, std::string>> expected;
  for (int file = 0; file < 4; ++file) {
    for (int i = 0; i < 8; ++i) {
      const uint64_t ts =
          (static_cast<uint64_t>(file) * 8 + i + 1) * 1000000ULL;
      const std::string key =
          MakeTsKey(5, ts, static_cast<uint64_t>(i));
      TickValue tick;
      tick.price = 10.5 + static_cast<double>(i);
      tick.bid = tick.price - 0.01;
      tick.ask = tick.price + 0.01;
      tick.volume = 100 + i;
      const std::string value = EncodeTickValue(tick);
      ASSERT_TRUE(tree->Put(key, value).ok());
      expected.emplace_back(key, value);
    }
    ASSERT_TRUE(
        tree->CreateCheckpoint(
            directory.Path("cp-" + std::to_string(file)))
            .ok());
  }

  std::string value;
  for (const auto& entry : expected) {
    ASSERT_TRUE(tree->Get(entry.first, &value).ok());
    EXPECT_EQ(value, entry.second);
  }
  tree.reset();

  VersionSetOptions version_options;
  version_options.enable_tiered_compaction = true;
  version_options.cold_tier_min_level = 1;
  version_options.cold_compression =
      BlockCompressionType::kMiniLz4;
  version_options.cold_enable_ts_columnar = true;
  version_options.sstable_options.format_version = 2;
  std::unique_ptr<VersionSet> versions;
  ASSERT_TRUE(
      VersionSet::Open(db_path, version_options, &versions).ok());
  const VersionPtr current = versions->CurrentVersion();
  EXPECT_TRUE(current->levels[0].empty());
  ASSERT_FALSE(current->levels[1].empty());
  for (const FileMetaData& metadata : current->levels[1]) {
    EXPECT_EQ(metadata.tier, 1U);
    EXPECT_TRUE(metadata.has_time_meta);
  }
}

TEST(LSMTreeTest,
     ScansMergeOverwritesAndDeletesAcrossMemTablesAndSSTables) {
  TempDir directory;
  LSMTOptions options;
  options.memtable_size_limit = 256;
  options.max_immutable_memtables = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());

  constexpr int kKeyCount = 50;
  constexpr int kRounds = 5;
  const std::string padding(120, 'p');
  std::map<std::string, std::string> expected;

  for (int round = 0; round < kRounds; ++round) {
    for (int i = 0; i < kKeyCount; ++i) {
      const std::string key = KeyFor(i);
      if ((i + round) % 7 == 3) {
        ASSERT_TRUE(tree->Delete(key).ok());
        expected.erase(key);
      } else {
        const std::string value = key + ":r" +
                                  std::to_string(round) + ":" +
                                  padding;
        ASSERT_TRUE(tree->Put(key, value).ok());
        expected[key] = value;
      }
    }
    if (round % 2 == 1) {
      ASSERT_TRUE(
          tree->CreateCheckpoint(
              directory.Path("cp-" + std::to_string(round)))
              .ok());
    }
  }

  std::vector<std::pair<std::string, std::string>> rows;
  ASSERT_TRUE(tree->Scan("", "", 1000, &rows).ok());
  std::vector<std::pair<std::string, std::string>>
      expected_rows(expected.begin(), expected.end());
  EXPECT_EQ(rows, expected_rows);

  const std::string start = KeyFor(10);
  const std::string end = KeyFor(30);
  ASSERT_TRUE(tree->Scan(start, end, 1000, &rows).ok());
  std::vector<std::pair<std::string, std::string>>
      expected_range;
  for (const auto& entry : expected_rows) {
    if (entry.first >= start && entry.first < end) {
      expected_range.push_back(entry);
    }
  }
  EXPECT_EQ(rows, expected_range);

  ASSERT_TRUE(tree->Scan(start, end, 4, &rows).ok());
  ASSERT_EQ(rows.size(), 4U);
  for (size_t i = 0; i < rows.size(); ++i) {
    EXPECT_EQ(rows[i], expected_range[i]);
  }
}

TEST(LSMTreeTest,
     ConcurrentScansObserveConsistentSortedSnapshots) {
  TempDir directory;
  LSMTOptions options;
  options.memtable_size_limit = 512;
  options.max_immutable_memtables = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(
      LSMTree::Open(directory.Path("db"), options, &tree).ok());

  constexpr int kKeyCount = 64;
  constexpr int kWriteCount = 2400;
  constexpr int kReaderCount = 3;
  constexpr int kScansPerReader = 300;
  const std::string padding(96, 'x');

  std::atomic<int> failures{0};
  std::atomic<int> writes_done{0};
  std::atomic<int> scans_done{0};
  std::atomic<bool> writer_done{false};

  std::thread writer([&] {
    for (int i = 0; i < kWriteCount; ++i) {
      const std::string key =
          KeyFor(static_cast<int>(i % kKeyCount));
      Status status;
      if (i % 11 == 0) {
        status = tree->Delete(key);
      } else {
        status = tree->Put(
            key, key + ":v:" + std::to_string(i) + ":" +
                     padding);
      }
      if (!status.ok()) {
        ++failures;
      } else {
        ++writes_done;
      }
    }
    writer_done.store(true, std::memory_order_release);
  });

  std::vector<std::thread> readers;
  for (int reader = 0; reader < kReaderCount; ++reader) {
    readers.emplace_back([&, reader] {
      size_t iteration = 0;
      while (iteration < kScansPerReader ||
             !writer_done.load(std::memory_order_acquire)) {
        const int start_index =
            static_cast<int>(
                (iteration * 7 + reader * 13) %
                (kKeyCount - 16));
        const std::string start = KeyFor(start_index);
        const std::string end =
            KeyFor(start_index + 12);
        const size_t limit = (iteration % 5 == 0) ? 1000 : 8;
        std::vector<std::pair<std::string, std::string>> rows;
        const Status status =
            tree->Scan(start, end, limit, &rows);
        if (!status.ok()) {
          ++failures;
          ++iteration;
          continue;
        }
        if (rows.size() > limit) {
          ++failures;
        }
        int prev_round = -1;
        int first_round = -1;
        int last_round = -1;
        for (size_t i = 0; i < rows.size(); ++i) {
          const std::string& key = rows[i].first;
          if (key < start || key >= end) {
            ++failures;
          }
          if (i > 0 && !(rows[i - 1].first < key)) {
            ++failures;
          }
          const std::string expected_prefix = key + ":";
          if (rows[i].second.compare(
                  0, expected_prefix.size(),
                  expected_prefix) != 0) {
            ++failures;
          }
          const std::string value_prefix = key + ":v:";
          if (rows[i].second.compare(
                  0, value_prefix.size(),
                  value_prefix) != 0) {
            ++failures;
            continue;
          }
          const size_t colon =
              rows[i].second.find(':', value_prefix.size());
          if (colon == std::string::npos ||
              colon == value_prefix.size()) {
            ++failures;
            continue;
          }
          int write_index = 0;
          bool parsed = true;
          for (size_t pos = value_prefix.size();
               pos < colon; ++pos) {
            const char ch = rows[i].second[pos];
            if (ch < '0' || ch > '9') {
              parsed = false;
              break;
            }
            write_index = write_index * 10 + (ch - '0');
          }
          if (!parsed) {
            ++failures;
            continue;
          }
          const int round = write_index / kKeyCount;
          if (first_round == -1) {
            first_round = round;
          }
          if (prev_round != -1 && round > prev_round) {
            ++failures;
          }
          prev_round = round;
          last_round = round;
        }
        if (first_round != -1 &&
            first_round - last_round > 1) {
          ++failures;
        }
        ++scans_done;
        ++iteration;
      }
    });
  }
  writer.join();
  for (std::thread& reader : readers) {
    reader.join();
  }

  EXPECT_EQ(failures.load(), 0);
  EXPECT_EQ(writes_done.load(), kWriteCount);
  EXPECT_GT(scans_done.load(), 0);
}

TEST(LSMTreeTest,
     ConcurrentScansSurviveCheckpointRestoreCycles) {
  TempDir directory;
  const std::string db_path = directory.Path("db");
  LSMTOptions options;
  options.memtable_size_limit = 512;
  options.max_immutable_memtables = 2;
  std::unique_ptr<LSMTree> tree;
  ASSERT_TRUE(LSMTree::Open(db_path, options, &tree).ok());

  constexpr int kKeyCount = 32;
  for (int i = 0; i < kKeyCount; ++i) {
    const std::string key = KeyFor(i);
    ASSERT_TRUE(tree->Put(key, key + ":seed:" +
                                  std::string(64, 's'))
                    .ok());
  }
  const std::string seed_checkpoint =
      directory.Path("seed-cp");
  ASSERT_TRUE(tree->CreateCheckpoint(seed_checkpoint).ok());
  // 检查点文件与活跃库存在硬链接，先复制为独立基线快照。
  const std::string pristine_checkpoint =
      directory.Path("pristine-cp");
  std::error_code copy_error;
  std::filesystem::copy(
      seed_checkpoint, pristine_checkpoint,
      std::filesystem::copy_options::recursive, copy_error);
  ASSERT_FALSE(copy_error) << copy_error.message();

  std::atomic<int> failures{0};
  std::atomic<bool> stop{false};
  std::atomic<int> scans_done{0};

  std::thread writer([&] {
    int i = 0;
    while (!stop.load(std::memory_order_acquire)) {
      const std::string key =
          KeyFor(i % kKeyCount);
      Status status;
      if (i % 9 == 0) {
        status = tree->Delete(key);
      } else {
        status = tree->Put(
            key, key + ":w:" + std::to_string(i) + ":" +
                     std::string(64, 'w'));
      }
      if (!status.ok()) {
        ++failures;
      }
      ++i;
      if (i >= 1200) {
        break;
      }
    }
  });

  std::vector<std::thread> readers;
  for (int reader = 0; reader < 2; ++reader) {
    readers.emplace_back([&, reader] {
      size_t iteration = 0;
      while (iteration < 200 || !stop.load(std::memory_order_acquire)) {
        std::vector<std::pair<std::string, std::string>> rows;
        const Status status = tree->Scan("", "", 1000, &rows);
        if (!status.ok()) {
          ++failures;
          ++iteration;
          continue;
        }
        for (size_t i = 0; i < rows.size(); ++i) {
          const std::string& key = rows[i].first;
          if (i > 0 && !(rows[i - 1].first < key)) {
            ++failures;
          }
          const std::string expected_prefix = key + ":";
          if (rows[i].second.compare(
                  0, expected_prefix.size(),
                  expected_prefix) != 0) {
            ++failures;
          }
        }
        ++scans_done;
        ++iteration;
      }
    });
  }

  for (int cycle = 0; cycle < 8; ++cycle) {
    const std::string restore_source =
        directory.Path("restore-cp-" +
                       std::to_string(cycle));
    std::error_code error;
    std::filesystem::copy(
        pristine_checkpoint, restore_source,
        std::filesystem::copy_options::recursive, error);
    EXPECT_FALSE(error) << error.message();
    if (error) {
      stop.store(true, std::memory_order_release);
      break;
    }
    const Status restore_status =
        tree->RestoreFromCheckpoint(restore_source);
    EXPECT_TRUE(restore_status.ok());
    if (!restore_status.ok()) {
      stop.store(true, std::memory_order_release);
      break;
    }
  }
  stop.store(true, std::memory_order_release);
  writer.join();
  for (std::thread& reader : readers) {
    reader.join();
  }

  EXPECT_EQ(failures.load(), 0);
  EXPECT_GT(scans_done.load(), 0);
}

}  // namespace
}  // namespace raftkv
