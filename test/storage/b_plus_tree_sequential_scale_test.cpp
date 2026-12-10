#include <algorithm>
#include <atomic>
#include <cstdint>
#include <numeric>
#include <random>
#include <set>
#include <thread>  // NOLINT(build/c++11)
#include <vector>

#include "buffer/buffer_pool_manager_instance.h"
#include "common/bustub_instance.h"
#include "gtest/gtest.h"
#include "storage/disk/disk_manager_memory.h"
#include "storage/index/b_plus_tree.h"
#include "storage/page/header_page.h"
#include "test_util.h"  // NOLINT(build/include_subdir)
#include "type/value_factory.h"

namespace bustub {
namespace {

using Key = GenericKey<8>;
using Comparator = GenericComparator<8>;
using Tree = BPlusTree<Key, RID, Comparator>;

auto MakeKey(int64_t value) -> Key {
  Key key;
  key.SetFromInteger(value);
  return key;
}

class BPlusTreeScaleTest : public ::testing::Test {
 protected:
  void SetUp() override {
    page_id_t header_id;
    ASSERT_NE(bpm_.NewPage(&header_id), nullptr);
    ASSERT_EQ(header_id, HEADER_PAGE_ID);
    ASSERT_TRUE(bpm_.UnpinPage(header_id, true));
  }

  void CheckRoot(page_id_t root_id) {
    bpm_.FlushAllPages();
    HeaderPage stored;
    disk_.ReadPage(HEADER_PAGE_ID, stored.GetData());
    page_id_t stored_root;
    ASSERT_TRUE(stored.GetRootId("scale", &stored_root));
    EXPECT_EQ(stored_root, root_id);
  }

  DiskManagerUnlimitedMemory disk_;
  BufferPoolManagerInstance bpm_{24, &disk_};
  std::unique_ptr<Schema> schema_{ParseCreateStatement("key bigint")};
  Comparator comparator_{schema_.get()};
};

TEST_F(BPlusTreeScaleTest, SequentialGrowthAndRandomShrink) {
  Tree tree("scale", &bpm_, comparator_, 7, 5);
  Transaction txn(0);
  std::vector<int64_t> keys(2400);
  std::iota(keys.begin(), keys.end(), 0);
  for (const auto key : keys) {
    ASSERT_TRUE(tree.Insert(MakeKey(key * 2), RID(0, key), &txn));
  }
  EXPECT_FALSE(tree.Insert(MakeKey(2), RID(0, 0), &txn));
  CheckRoot(tree.GetRootPageId());

  std::mt19937 rng(15445);
  std::shuffle(keys.begin(), keys.end(), rng);
  std::set<int64_t> remaining(keys.begin(), keys.end());
  for (const auto key : keys) {
    std::vector<RID> found;
    ASSERT_TRUE(tree.GetValue(MakeKey(key * 2), &found));
    ASSERT_EQ(found, (std::vector<RID>{RID(0, key)}));
    tree.Remove(MakeKey(key * 2), &txn);
    remaining.erase(key);
    EXPECT_FALSE(tree.GetValue(MakeKey(key * 2), &found));

    if (remaining.size() % 150 == 0) {
      auto it = tree.Begin();
      for (const auto expected : remaining) {
        ASSERT_NE(it, tree.End());
        EXPECT_EQ((*it).second, RID(0, expected));
        ++it;
      }
      EXPECT_EQ(it, tree.End());
      CheckRoot(tree.GetRootPageId());
    }
  }
  EXPECT_TRUE(tree.IsEmpty());
  EXPECT_TRUE(txn.GetPageSet()->empty());
  EXPECT_TRUE(txn.GetDeletedPageSet()->empty());
  ASSERT_TRUE(tree.Insert(MakeKey(10), RID(0, 10)));
  CheckRoot(tree.GetRootPageId());
}

TEST_F(BPlusTreeScaleTest, LowerBoundAcrossLeaves) {
  Tree tree("scale", &bpm_, comparator_, 3, 4);
  EXPECT_EQ(tree.Begin(), tree.End());
  for (int value : {10, 20, 30, 40, 50, 60}) {
    ASSERT_TRUE(tree.Insert(MakeKey(value), RID(0, value)));
  }

  auto cursor = tree.Begin(MakeKey(29));
  ASSERT_NE(cursor, tree.End());
  EXPECT_EQ((*cursor).second, RID(0, 30));
  auto copy = cursor;
  ++cursor;
  EXPECT_EQ((*cursor).second, RID(0, 40));
  EXPECT_EQ((*copy).second, RID(0, 30));
  EXPECT_EQ(tree.Begin(MakeKey(61)), tree.End());
}

TEST_F(BPlusTreeScaleTest, WritersAndScannerDuringSplitsAndMerges) {
  Tree tree("scale", &bpm_, comparator_, 5, 5);
  for (int i = 1; i <= 400; ++i) {
    ASSERT_TRUE(tree.Insert(MakeKey(i * 2), RID(0, i * 2)));
  }
  std::atomic<bool> start{false};
  std::thread inserter([&] {
    while (!start.load()) {
      std::this_thread::yield();
    }
    Transaction txn(1);
    for (int i = 1; i <= 400; ++i) {
      EXPECT_TRUE(tree.Insert(MakeKey(i * 2 - 1), RID(0, i * 2 - 1), &txn));
    }
  });
  std::thread remover([&] {
    while (!start.load()) {
      std::this_thread::yield();
    }
    Transaction txn(2);
    for (int i = 400; i > 0; --i) {
      tree.Remove(MakeKey(i * 2), &txn);
    }
  });

  start.store(true);
  for (int scan = 0; scan < 3; ++scan) {
    uint32_t previous = 0;
    for (auto it = tree.Begin(); it != tree.End(); ++it) {
      const auto value = (*it).second.GetSlotNum();
      EXPECT_LT(previous, value);
      previous = value;
    }
  }
  inserter.join();
  remover.join();

  auto it = tree.Begin();
  for (int i = 1; i <= 400; ++i) {
    ASSERT_NE(it, tree.End());
    EXPECT_EQ((*it).second, RID(0, i * 2 - 1));
    ++it;
  }
  EXPECT_EQ(it, tree.End());
}

TEST(BPlusTreeAllocationTest, FailedSplitCanBeRetried) {
  DiskManagerUnlimitedMemory disk;
  BufferPoolManagerInstance bpm(4, &disk);
  page_id_t header_id;
  ASSERT_NE(bpm.NewPage(&header_id), nullptr);
  ASSERT_TRUE(bpm.UnpinPage(header_id, true));

  auto schema = ParseCreateStatement("key bigint");
  Tree tree("scale", &bpm, Comparator(schema.get()), 3, 4);
  ASSERT_TRUE(tree.Insert(MakeKey(1), RID(0, 1)));
  ASSERT_TRUE(tree.Insert(MakeKey(2), RID(0, 2)));

  page_id_t pinned_id;
  ASSERT_NE(bpm.NewPage(&pinned_id), nullptr);
  Transaction txn(0);
  const auto root_before_split = tree.GetRootPageId();
  EXPECT_THROW(tree.Insert(MakeKey(3), RID(0, 3), &txn), Exception);
  EXPECT_EQ(tree.GetRootPageId(), root_before_split);
  EXPECT_EQ(tree.Begin(MakeKey(3)), tree.End());
  EXPECT_TRUE(txn.GetPageSet()->empty());
  ASSERT_TRUE(bpm.UnpinPage(pinned_id, false));
  ASSERT_TRUE(tree.Insert(MakeKey(3), RID(0, 3), &txn));
  std::vector<RID> found;
  EXPECT_TRUE(tree.GetValue(MakeKey(3), &found));
  EXPECT_EQ(found, (std::vector<RID>{RID(0, 3)}));
}

TEST(BPlusTreeCatalogTest, IndexMetadataDoesNotOverwriteTablePage) {
  BustubInstance db;
  Transaction txn(0);
  auto schema = ParseCreateStatement("a bigint");
  auto *table = db.catalog_->CreateTable(&txn, "t", *schema);
  ASSERT_NE(table, nullptr);

  const Tuple tuple({ValueFactory::GetBigIntValue(17)}, schema.get());
  RID rid;
  ASSERT_TRUE(table->table_->InsertTuple(tuple, &rid, &txn));
  EXPECT_NE(rid.GetPageId(), HEADER_PAGE_ID);

  auto *index = db.catalog_->CreateIndex<Key, RID, Comparator>(&txn, "t_idx", "t", *schema, *schema, {0},
                                                               sizeof(int64_t), HashFunction<Key>{});
  ASSERT_NE(index, nullptr);
  std::vector<RID> found;
  index->index_->ScanKey(tuple, &found, &txn);
  ASSERT_EQ(found, (std::vector<RID>{rid}));

  Tuple retrieved;
  ASSERT_TRUE(table->table_->GetTuple(rid, &retrieved, &txn, false));
  EXPECT_EQ(retrieved.GetValue(schema.get(), 0).GetAs<int64_t>(), 17);
}

}  // namespace
}  // namespace bustub
