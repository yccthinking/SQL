#include <algorithm>
#include <cassert>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>  // NOLINT(build/c++11)
#include <optional>
#include <string>
#include <thread>  // NOLINT(build/c++11)
#include <utility>

#include "common/exception.h"
#include "common/logger.h"
#include "common/rid.h"
#include "storage/index/b_plus_tree.h"
#include "storage/page/header_page.h"

namespace bustub {
namespace {

enum class PageLatch { NONE, READ, WRITE };

struct ReleasePage {
  BufferPoolManager *bpm_{nullptr};
  PageLatch latch_{PageLatch::NONE};
  bool dirty_{false};
  bool discard_{false};

  void operator()(Page *page) const {
    const auto id = page->GetPageId();
    if (latch_ == PageLatch::READ) {
      page->RUnlatch();
    } else if (latch_ == PageLatch::WRITE) {
      page->WUnlatch();
    }
    bpm_->UnpinPage(id, dirty_);
    if (discard_) {
      bpm_->DeletePage(id);
    }
  }
};

using PageGuard = std::unique_ptr<Page, ReleasePage>;

auto FetchPage(BufferPoolManager *bpm, page_id_t id, PageLatch latch, bool no_wait = false) -> PageGuard {
  PageGuard page(bpm->FetchPage(id), ReleasePage{bpm});
  if (page == nullptr) {
    throw Exception(ExceptionType::OUT_OF_MEMORY, "B+ tree could not fetch a page from the buffer pool");
  }
  if (latch == PageLatch::READ) {
    if (no_wait) {
      if (!page->TryRLatch()) {
        return {};
      }
    } else {
      page->RLatch();
    }
  } else if (latch == PageLatch::WRITE) {
    page->WLatch();
  }
  page.get_deleter().latch_ = latch;
  return page;
}

auto ReservePage(BufferPoolManager *bpm) -> PageGuard {
  page_id_t id;
  PageGuard page(bpm->NewPage(&id), ReleasePage{bpm, PageLatch::NONE, false, true});
  if (page == nullptr) {
    throw Exception(ExceptionType::OUT_OF_MEMORY, "B+ tree could not allocate a page from the buffer pool");
  }
  return page;
}

void PublishPage(PageGuard *page) {
  page->get_deleter().discard_ = false;
  page->get_deleter().dirty_ = true;
}

template <typename Node>
auto AsNode(Page *page) -> Node * {
  return reinterpret_cast<Node *>(page->GetData());
}

}  // namespace

INDEX_TEMPLATE_ARGUMENTS
class BPLUSTREE_TYPE::WriteContext {
 public:
  WriteContext(BufferPoolManager *bpm, std::shared_mutex &root_latch, Transaction *transaction)
      : bpm_(bpm), transaction_(transaction), root_lock_(root_latch) {
    if (transaction_ == nullptr) {
      transaction_ = &local_transaction_.emplace(INVALID_TXN_ID);
    }
    pages_ = transaction_->GetPageSet().get();
    assert(pages_->empty() && transaction_->GetDeletedPageSet()->empty());
  }

  ~WriteContext() {
    ReleaseAncestors();
    auto deleted_pages = transaction_->GetDeletedPageSet();
    for (auto id : *deleted_pages) {
      bpm_->DeletePage(id);
    }
    deleted_pages->clear();
  }

  auto Pages() const -> const std::deque<Page *> & { return *pages_; }

  void Keep(PageGuard *page) {
    transaction_->AddIntoPageSet(page->get());
    static_cast<void>(page->release());
  }

  void MarkDirty() { dirty_ = true; }

  void Retire(page_id_t id) { transaction_->AddIntoDeletedPageSet(id); }

  void ReleaseAncestors() {
    if (root_lock_.owns_lock()) {
      root_lock_.unlock();
    }
    const ReleasePage release{bpm_, PageLatch::WRITE, dirty_};
    for (auto *page : *pages_) {
      release(page);
    }
    pages_->clear();
  }

  void ReleaseLast() {
    auto *page = pages_->back();
    pages_->pop_back();
    const ReleasePage release{bpm_, PageLatch::WRITE, dirty_};
    release(page);
  }

 private:
  BufferPoolManager *bpm_;
  std::optional<Transaction> local_transaction_;
  Transaction *transaction_;
  std::unique_lock<std::shared_mutex> root_lock_;
  std::deque<Page *> *pages_{nullptr};
  bool dirty_{false};
};

INDEX_TEMPLATE_ARGUMENTS
BPLUSTREE_TYPE::BPlusTree(std::string name, BufferPoolManager *buffer_pool_manager, const KeyComparator &comparator,
                          int leaf_max_size, int internal_max_size)
    : index_name_(std::move(name)),
      root_page_id_(INVALID_PAGE_ID),
      buffer_pool_manager_(buffer_pool_manager),
      comparator_(comparator),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size) {
  if (leaf_max_size_ < 2 || leaf_max_size_ > static_cast<int>(LEAF_PAGE_SIZE) || internal_max_size_ < 3 ||
      internal_max_size_ > static_cast<int>(InternalPage::Capacity())) {
    throw Exception(ExceptionType::OUT_OF_RANGE, "invalid B+ tree page capacity");
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmpty() const -> bool {
  std::shared_lock lock(root_latch_);
  return root_page_id_ == INVALID_PAGE_ID;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageId() -> page_id_t {
  std::shared_lock lock(root_latch_);
  return root_page_id_;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindLeafForRead(const KeyType *key) -> Page * {
  std::shared_lock root_lock(root_latch_);
  if (root_page_id_ == INVALID_PAGE_ID) {
    return nullptr;
  }
  auto page = FetchPage(buffer_pool_manager_, root_page_id_, PageLatch::READ);
  root_lock.unlock();

  while (!AsNode<BPlusTreePage>(page.get())->IsLeafPage()) {
    const auto *parent = AsNode<InternalPage>(page.get());
    const auto child = key == nullptr ? parent->ValueAt(0) : parent->Lookup(*key, comparator_);
    // The parent remains read-latched until the child is pinned and read-latched.
    page = FetchPage(buffer_pool_manager_, child, PageLatch::READ);
  }
  return page.release();
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindLeafForWrite(const KeyType &key, Operation operation, WriteContext *context) -> Page * {
  assert(root_page_id_ != INVALID_PAGE_ID);
  auto id = root_page_id_;
  for (;;) {
    auto page = FetchPage(buffer_pool_manager_, id, PageLatch::WRITE);
    auto *node = AsNode<BPlusTreePage>(page.get());
    bool safe;
    if (operation == Operation::INSERT) {
      safe = node->GetSize() + static_cast<int>(node->IsLeafPage()) < node->GetMaxSize();
    } else {
      const int minimum = node->IsRootPage() ? (node->IsLeafPage() ? 1 : 2) : node->GetMinSize();
      safe = node->GetSize() > minimum;
    }
    if (safe) {
      context->ReleaseAncestors();
    }
    context->Keep(&page);
    if (node->IsLeafPage()) {
      return context->Pages().back();
    }
    id = reinterpret_cast<InternalPage *>(node)->Lookup(key, comparator_);
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValue(const KeyType &key, std::vector<ValueType> *result, Transaction * /*transaction*/)
    -> bool {
  PageGuard page(FindLeafForRead(&key), ReleasePage{buffer_pool_manager_, PageLatch::READ});
  if (page == nullptr) {
    return false;
  }
  const auto *leaf = AsNode<LeafPage>(page.get());
  const int index = leaf->KeyIndex(key, comparator_);
  if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0) {
    return false;
  }
  result->push_back(leaf->GetItem(index).second);
  return true;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::UpdateRootPageId(Page *header, page_id_t root_id) {
  auto *metadata = static_cast<HeaderPage *>(header);
  if (!metadata->UpdateRecord(index_name_, root_id)) {
    constexpr int max_records = (BUSTUB_PAGE_SIZE - 4) / 36;
    if (metadata->GetRecordCount() >= max_records) {
      throw Exception(ExceptionType::OUT_OF_MEMORY, "B+ tree root metadata page is full");
    }
    metadata->InsertRecord(index_name_, root_id);
  }
  root_page_id_ = root_id;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::SetParent(page_id_t child_id, page_id_t parent_id, const WriteContext &context, Page *new_child) {
  if (new_child != nullptr && new_child->GetPageId() == child_id) {
    AsNode<BPlusTreePage>(new_child)->SetParentPageId(parent_id);
    return;
  }
  for (auto *held : context.Pages()) {
    if (held->GetPageId() == child_id) {
      AsNode<BPlusTreePage>(held)->SetParentPageId(parent_id);
      return;
    }
  }
  auto child = FetchPage(buffer_pool_manager_, child_id, PageLatch::WRITE);
  AsNode<BPlusTreePage>(child.get())->SetParentPageId(parent_id);
  child.get_deleter().dirty_ = true;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Insert(const KeyType &key, const ValueType &value, Transaction *transaction) -> bool {
  WriteContext context(buffer_pool_manager_, root_latch_, transaction);
  if (root_page_id_ == INVALID_PAGE_ID) {
    auto page = ReservePage(buffer_pool_manager_);
    if (page->GetPageId() == HEADER_PAGE_ID) {
      throw Exception("reserve the header page before inserting into a B+ tree");
    }
    auto header = FetchPage(buffer_pool_manager_, HEADER_PAGE_ID, PageLatch::WRITE);
    auto *root = AsNode<LeafPage>(page.get());
    root->Init(page->GetPageId(), INVALID_PAGE_ID, leaf_max_size_);
    root->InsertAt(0, {key, value});
    UpdateRootPageId(header.get(), root->GetPageId());
    header.get_deleter().dirty_ = true;
    PublishPage(&page);
    return true;
  }

  auto *leaf = AsNode<LeafPage>(FindLeafForWrite(key, Operation::INSERT, &context));
  const int index = leaf->KeyIndex(key, comparator_);
  if (index < leaf->GetSize() && comparator_(leaf->KeyAt(index), key) == 0) {
    return false;
  }
  if (leaf->GetSize() + 1 < leaf->GetMaxSize()) {
    context.MarkDirty();
    leaf->InsertAt(index, {key, value});
    return true;
  }

  // Reserve all split pages before editing the tree. A failed allocation leaves the index unchanged.
  const auto &path = context.Pages();
  std::size_t splits = 1;
  while (splits < path.size()) {
    const auto *parent = AsNode<InternalPage>(path[path.size() - splits - 1]);
    if (parent->GetSize() < parent->GetMaxSize()) {
      break;
    }
    ++splits;
  }
  const bool split_root = splits == path.size();
  PageGuard header;
  if (split_root) {
    header = FetchPage(buffer_pool_manager_, HEADER_PAGE_ID, PageLatch::WRITE);
  }
  std::vector<PageGuard> reserved;
  const auto reservation_count = splits + static_cast<std::size_t>(split_root);
  reserved.reserve(reservation_count);
  for (std::size_t i = 0; i < reservation_count; ++i) {
    reserved.push_back(ReservePage(buffer_pool_manager_));
  }

  context.MarkDirty();
  auto right_page = std::move(reserved[0]);
  auto *right_leaf = AsNode<LeafPage>(right_page.get());
  right_leaf->Init(right_page->GetPageId(), leaf->GetParentPageId(), leaf_max_size_);
  leaf->InsertAt(index, {key, value});
  leaf->MoveSuffixTo(leaf->GetSize() / 2, right_leaf);
  right_leaf->SetNextPageId(leaf->GetNextPageId());
  leaf->SetNextPageId(right_leaf->GetPageId());
  auto separator = right_leaf->KeyAt(0);

  for (std::size_t level = 1; level < splits; ++level) {
    auto *parent = AsNode<InternalPage>(path[path.size() - 2]);
    const int slot = parent->ValueIndex(path.back()->GetPageId()) + 1;
    auto next_right_page = std::move(reserved[level]);
    auto *next_right = AsNode<InternalPage>(next_right_page.get());
    next_right->Init(next_right_page->GetPageId(), parent->GetParentPageId(), internal_max_size_);
    separator = parent->SplitInsert(slot, separator, right_page->GetPageId(), next_right);
    for (int i = 0; i < next_right->GetSize(); ++i) {
      SetParent(next_right->ValueAt(i), next_right->GetPageId(), context, right_page.get());
    }
    PublishPage(&right_page);
    right_page = std::move(next_right_page);
    context.ReleaseLast();
  }

  auto *left = AsNode<BPlusTreePage>(path.back());
  const auto right_id = right_page->GetPageId();
  if (split_root) {
    auto &new_root_page = reserved.back();
    auto *new_root = AsNode<InternalPage>(new_root_page.get());
    new_root->Init(new_root_page->GetPageId(), INVALID_PAGE_ID, internal_max_size_);
    const auto new_root_id = new_root->GetPageId();
    new_root->InsertAt(0, KeyType{}, left->GetPageId());
    new_root->InsertAt(1, separator, right_id);
    left->SetParentPageId(new_root_id);
    AsNode<BPlusTreePage>(right_page.get())->SetParentPageId(new_root_id);
    UpdateRootPageId(header.get(), new_root_id);
    header.get_deleter().dirty_ = true;
    PublishPage(&new_root_page);
  } else {
    auto *parent = AsNode<InternalPage>(path[path.size() - 2]);
    parent->InsertAt(parent->ValueIndex(left->GetPageId()) + 1, separator, right_id);
  }
  PublishPage(&right_page);
  return true;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RebalanceLeaf(LeafPage *left, LeafPage *right, InternalPage *parent, int right_index, bool borrow,
                                   bool target_is_left) {
  if (!borrow) {
    right->MoveSuffixTo(0, left);
    left->SetNextPageId(right->GetNextPageId());
    return;
  }
  if (target_is_left) {
    left->InsertAt(left->GetSize(), right->GetItem(0));
    right->RemoveAt(0);
  } else {
    const int last = left->GetSize() - 1;
    right->InsertAt(0, left->GetItem(last));
    left->RemoveAt(last);
  }
  parent->SetKeyAt(right_index, right->KeyAt(0));
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RebalanceInternal(InternalPage *left, InternalPage *right, InternalPage *parent, int right_index,
                                       bool borrow, bool target_is_left, const WriteContext &context) {
  const auto separator = parent->KeyAt(right_index);
  if (!borrow) {
    for (int i = 0; i < right->GetSize(); ++i) {
      const auto child = right->ValueAt(i);
      SetParent(child, left->GetPageId(), context);
      left->InsertAt(left->GetSize(), i == 0 ? separator : right->KeyAt(i), child);
    }
    return;
  }
  if (target_is_left) {
    const auto child = right->ValueAt(0);
    SetParent(child, left->GetPageId(), context);
    left->InsertAt(left->GetSize(), separator, child);
    parent->SetKeyAt(right_index, right->KeyAt(1));
    right->RemoveAt(0);
    right->SetKeyAt(0, KeyType{});
  } else {
    const int last = left->GetSize() - 1;
    const auto child = left->ValueAt(last);
    SetParent(child, right->GetPageId(), context);
    right->SetKeyAt(0, separator);
    right->InsertAt(0, KeyType{}, child);
    parent->SetKeyAt(right_index, left->KeyAt(last));
    left->RemoveAt(last);
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Remove(const KeyType &key, Transaction *transaction) {
  WriteContext context(buffer_pool_manager_, root_latch_, transaction);
  if (root_page_id_ == INVALID_PAGE_ID) {
    return;
  }
  auto *leaf = AsNode<LeafPage>(FindLeafForWrite(key, Operation::REMOVE, &context));
  const int index = leaf->KeyIndex(key, comparator_);
  if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0) {
    return;
  }

  struct RebalanceStep {
    PageGuard sibling_;
    int right_index_;
    bool target_is_left_;
    bool borrow_;
  };
  std::vector<RebalanceStep> steps;
  PageGuard header;
  const auto &path = context.Pages();
  for (std::size_t depth = path.size(); depth > 0; --depth) {
    const auto *node = AsNode<BPlusTreePage>(path[depth - 1]);
    if (node->IsRootPage()) {
      if (node->GetSize() == (node->IsLeafPage() ? 1 : 2)) {
        header = FetchPage(buffer_pool_manager_, HEADER_PAGE_ID, PageLatch::WRITE);
      }
      break;
    }
    if (node->GetSize() > node->GetMinSize()) {
      break;
    }
    assert(depth > 1);
    const auto *parent = AsNode<InternalPage>(path[depth - 2]);
    const int child_index = parent->ValueIndex(node->GetPageId());
    assert(child_index >= 0);
    const int sibling_index = child_index == 0 ? 1 : child_index - 1;
    auto sibling = FetchPage(buffer_pool_manager_, parent->ValueAt(sibling_index), PageLatch::WRITE);
    const auto *sibling_node = AsNode<BPlusTreePage>(sibling.get());
    const bool borrow = sibling_node->GetSize() > sibling_node->GetMinSize();
    steps.push_back({std::move(sibling), std::max(child_index, sibling_index), child_index == 0, borrow});
    if (borrow) {
      break;
    }
  }

  // Separators are lower bounds. Deleting a first key from a safe leaf does not require changing its parent.
  context.MarkDirty();
  leaf->RemoveAt(index);
  for (auto &step : steps) {
    auto *node = AsNode<BPlusTreePage>(path.back());
    auto *sibling = AsNode<BPlusTreePage>(step.sibling_.get());
    auto *parent = AsNode<InternalPage>(path[path.size() - 2]);
    auto *left = step.target_is_left_ ? node : sibling;
    auto *right = step.target_is_left_ ? sibling : node;
    step.sibling_.get_deleter().dirty_ = true;
    if (node->IsLeafPage()) {
      RebalanceLeaf(reinterpret_cast<LeafPage *>(left), reinterpret_cast<LeafPage *>(right), parent, step.right_index_,
                    step.borrow_, step.target_is_left_);
    } else {
      RebalanceInternal(reinterpret_cast<InternalPage *>(left), reinterpret_cast<InternalPage *>(right), parent,
                        step.right_index_, step.borrow_, step.target_is_left_, context);
    }

    if (!step.borrow_) {
      context.Retire(right->GetPageId());
      parent->RemoveAt(step.right_index_);
    }
    step.sibling_.reset();
    context.ReleaseLast();
  }

  if (header != nullptr) {
    auto *old_root = AsNode<BPlusTreePage>(path.back());
    auto new_root_id = INVALID_PAGE_ID;
    if (!old_root->IsLeafPage()) {
      new_root_id = reinterpret_cast<InternalPage *>(old_root)->ValueAt(0);
      SetParent(new_root_id, INVALID_PAGE_ID, context);
    }
    context.Retire(old_root->GetPageId());
    UpdateRootPageId(header.get(), new_root_id);
    header.get_deleter().dirty_ = true;
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::ScanFrom(const KeyType *key, bool exclusive) -> INDEXITERATOR_TYPE {
  for (;;) {
    PageGuard page(FindLeafForRead(key), ReleasePage{buffer_pool_manager_, PageLatch::READ});
    if (page == nullptr) {
      return End();
    }
    for (;;) {
      const auto *leaf = AsNode<LeafPage>(page.get());
      int index = key == nullptr ? 0 : leaf->KeyIndex(*key, comparator_);
      if (exclusive && index < leaf->GetSize() && comparator_(leaf->KeyAt(index), *key) == 0) {
        ++index;
      }
      if (index < leaf->GetSize()) {
        // Copy the current leaf's suffix so a live iterator does not hold a pin or latch between calls.
        std::vector<MappingType> entries;
        entries.reserve(leaf->GetSize() - index);
        for (; index < leaf->GetSize(); ++index) {
          entries.push_back(leaf->GetItem(index));
        }
        return INDEXITERATOR_TYPE(this, std::move(entries));
      }

      const auto next_id = leaf->GetNextPageId();
      if (next_id == INVALID_PAGE_ID) {
        return End();
      }
      auto next = FetchPage(buffer_pool_manager_, next_id, PageLatch::READ, true);
      if (next == nullptr) {
        // A sibling writer may need this leaf. Unlatch before retrying from the root.
        break;
      }
      page = std::move(next);
    }
    page.reset();
    std::this_thread::yield();
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin() -> INDEXITERATOR_TYPE { return ScanFrom(nullptr, false); }

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin(const KeyType &key) -> INDEXITERATOR_TYPE { return ScanFrom(&key, false); }

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::End() -> INDEXITERATOR_TYPE { return INDEXITERATOR_TYPE(); }

/*
 * This method is used for test only
 * Read data from file and insert one by one
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input >> key) {
    KeyType index_key;
    index_key.SetFromInteger(key);
    RID rid(key);
    Insert(index_key, rid, transaction);
  }
}
/*
 * This method is used for test only
 * Read data from file and remove one by one
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RemoveFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input >> key) {
    KeyType index_key;
    index_key.SetFromInteger(key);
    Remove(index_key, transaction);
  }
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Draw(BufferPoolManager *bpm, const std::string &outf) {
  if (IsEmpty()) {
    LOG_WARN("Draw an empty tree");
    return;
  }
  std::ofstream out(outf);
  out << "digraph G {" << std::endl;
  ToGraph(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm, out);
  out << "}" << std::endl;
  out.flush();
  out.close();
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Print(BufferPoolManager *bpm) {
  if (IsEmpty()) {
    LOG_WARN("Print an empty tree");
    return;
  }
  ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm);
}

/**
 * This method is used for debug only, You don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 * @param out
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToGraph(BPlusTreePage *page, BufferPoolManager *bpm, std::ofstream &out) const {
  std::string leaf_prefix("LEAF_");
  std::string internal_prefix("INT_");
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    // Print node name
    out << leaf_prefix << leaf->GetPageId();
    // Print node properties
    out << "[shape=plain color=green ";
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">P=" << leaf->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">"
        << "max_size=" << leaf->GetMaxSize() << ",min_size=" << leaf->GetMinSize() << ",size=" << leaf->GetSize()
        << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < leaf->GetSize(); i++) {
      out << "<TD>" << leaf->KeyAt(i) << "</TD>\n";
    }
    out << "</TR>";
    // Print table end
    out << "</TABLE>>];\n";
    // Print Leaf node link if there is a next page
    if (leaf->GetNextPageId() != INVALID_PAGE_ID) {
      out << leaf_prefix << leaf->GetPageId() << " -> " << leaf_prefix << leaf->GetNextPageId() << ";\n";
      out << "{rank=same " << leaf_prefix << leaf->GetPageId() << " " << leaf_prefix << leaf->GetNextPageId() << "};\n";
    }

    // Print parent links if there is a parent
    if (leaf->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << leaf->GetParentPageId() << ":p" << leaf->GetPageId() << " -> " << leaf_prefix
          << leaf->GetPageId() << ";\n";
    }
  } else {
    auto *inner = reinterpret_cast<InternalPage *>(page);
    // Print node name
    out << internal_prefix << inner->GetPageId();
    // Print node properties
    out << "[shape=plain color=pink ";  // why not?
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">P=" << inner->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">"
        << "max_size=" << inner->GetMaxSize() << ",min_size=" << inner->GetMinSize() << ",size=" << inner->GetSize()
        << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < inner->GetSize(); i++) {
      out << "<TD PORT=\"p" << inner->ValueAt(i) << "\">";
      if (i > 0) {
        out << inner->KeyAt(i);
      } else {
        out << " ";
      }
      out << "</TD>\n";
    }
    out << "</TR>";
    // Print table end
    out << "</TABLE>>];\n";
    // Print Parent link
    if (inner->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << inner->GetParentPageId() << ":p" << inner->GetPageId() << " -> " << internal_prefix
          << inner->GetPageId() << ";\n";
    }
    // Draw children without keeping pointers to frames after recursion unpins them.
    bool previous_child_is_internal = false;
    for (int i = 0; i < inner->GetSize(); i++) {
      const auto child_id = inner->ValueAt(i);
      auto *child_page = reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(child_id)->GetData());
      const bool child_is_internal = !child_page->IsLeafPage();
      ToGraph(child_page, bpm, out);
      if (previous_child_is_internal && child_is_internal) {
        out << "{rank=same " << internal_prefix << inner->ValueAt(i - 1) << " " << internal_prefix << child_id
            << "};\n";
      }
      previous_child_is_internal = child_is_internal;
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

/**
 * This function is for debug only, you don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToString(BPlusTreePage *page, BufferPoolManager *bpm) const {
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    std::cout << "Leaf Page: " << leaf->GetPageId() << " parent: " << leaf->GetParentPageId()
              << " next: " << leaf->GetNextPageId() << std::endl;
    for (int i = 0; i < leaf->GetSize(); i++) {
      std::cout << leaf->KeyAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
  } else {
    auto *internal = reinterpret_cast<InternalPage *>(page);
    std::cout << "Internal Page: " << internal->GetPageId() << " parent: " << internal->GetParentPageId() << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      std::cout << internal->KeyAt(i) << ": " << internal->ValueAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(internal->ValueAt(i))->GetData()), bpm);
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

template class BPlusTree<GenericKey<4>, RID, GenericComparator<4>>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>>;
template class BPlusTree<GenericKey<16>, RID, GenericComparator<16>>;
template class BPlusTree<GenericKey<32>, RID, GenericComparator<32>>;
template class BPlusTree<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
