//===----------------------------------------------------------------------===//
//
//                         CMU-DB Project (15-445/645)
//                         ***DO NO SHARE PUBLICLY***
//
// Identification: src/page/b_plus_tree_internal_page.cpp
//
// Copyright (c) 2018, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <array>
#include <cassert>

#include "storage/page/b_plus_tree_internal_page.h"

namespace bustub {
/*****************************************************************************
 * HELPER METHODS AND UTILITIES
 *****************************************************************************/
/*
 * Init method after creating a new internal page
 * Including set page type, set current size, set page id, set parent id and set
 * max page size
 */
INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::Init(page_id_t page_id, page_id_t parent_id, int max_size) {
  static_assert(sizeof(B_PLUS_TREE_INTERNAL_PAGE_TYPE) <= BUSTUB_PAGE_SIZE);
  assert(max_size >= 3 && max_size <= static_cast<int>(INTERNAL_PAGE_SIZE));
  SetPageType(IndexPageType::INTERNAL_PAGE);
  SetLSN();
  SetSize(0);
  SetMaxSize(max_size);
  SetParentPageId(parent_id);
  SetPageId(page_id);
}
/*
 * Helper method to get/set the key associated with input "index"(a.k.a
 * array offset)
 */
INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::KeyAt(int index) const -> KeyType {
  assert(index >= 0 && index < GetSize());
  return array_[index].first;
}

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::SetKeyAt(int index, const KeyType &key) {
  assert(index >= 0 && index < GetSize());
  array_[index].first = key;
}

/*
 * Helper method to get the value associated with input "index"(a.k.a array
 * offset)
 */
INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::ValueAt(int index) const -> ValueType {
  assert(index >= 0 && index < GetSize());
  return array_[index].second;
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::ValueIndex(ValueType value) const -> int {
  const auto *end = array_ + GetSize();
  const auto *it = std::find_if(array_, end, [&](const MappingType &item) { return item.second == value; });
  return it == end ? -1 : static_cast<int>(it - array_);
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::Lookup(const KeyType &key, const KeyComparator &comparator) const -> ValueType {
  assert(GetSize() > 0);
  const auto *it = std::upper_bound(
      array_ + 1, array_ + GetSize(), key,
      [&](const KeyType &bound, const MappingType &item) { return comparator(bound, item.first) < 0; });
  return (it - 1)->second;
}

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::InsertAt(int index, const KeyType &key, ValueType value) {
  assert(index >= 0 && index <= GetSize() && GetSize() < GetMaxSize());
  std::move_backward(array_ + index, array_ + GetSize(), array_ + GetSize() + 1);
  array_[index] = {key, value};
  IncreaseSize(1);
}

INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_INTERNAL_PAGE_TYPE::RemoveAt(int index) {
  assert(index >= 0 && index < GetSize());
  std::move(array_ + index + 1, array_ + GetSize(), array_ + index);
  IncreaseSize(-1);
}

INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_INTERNAL_PAGE_TYPE::SplitInsert(int index, const KeyType &key, ValueType value,
                                                 BPlusTreeInternalPage *recipient) -> KeyType {
  assert(GetSize() == GetMaxSize() && index > 0 && index <= GetSize());
  // The overflow entry is staged off-page, including when the on-page array is at physical capacity.
  std::array<MappingType, INTERNAL_PAGE_SIZE + 1> items;
  std::copy_n(array_, index, items.begin());
  items[index] = {key, value};
  std::copy(array_ + index, array_ + GetSize(), items.begin() + index + 1);

  const int total = GetSize() + 1;
  const int left_size = total / 2;
  const auto separator = items[left_size].first;
  std::copy_n(items.begin(), left_size, array_);
  std::copy_n(items.begin() + left_size, total - left_size, recipient->array_);
  recipient->array_[0].first = KeyType{};
  recipient->SetSize(total - left_size);
  SetSize(left_size);
  return separator;
}

// valuetype for internalNode should be page id_t
template class BPlusTreeInternalPage<GenericKey<4>, page_id_t, GenericComparator<4>>;
template class BPlusTreeInternalPage<GenericKey<8>, page_id_t, GenericComparator<8>>;
template class BPlusTreeInternalPage<GenericKey<16>, page_id_t, GenericComparator<16>>;
template class BPlusTreeInternalPage<GenericKey<32>, page_id_t, GenericComparator<32>>;
template class BPlusTreeInternalPage<GenericKey<64>, page_id_t, GenericComparator<64>>;
}  // namespace bustub
