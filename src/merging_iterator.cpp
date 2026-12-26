#include "sediment/merging_iterator.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace sediment {

MergingIterator::MergingIterator(
    KeyComparator comparator, std::vector<std::unique_ptr<Iterator>> children)
    : comparator_(comparator), children_(std::move(children)) {}

bool MergingIterator::ComesAfter(size_t a, size_t b) const {
  const int c = comparator_(children_[a]->key(), children_[b]->key());
  return c != 0 ? c > 0 : a > b;
}

void MergingIterator::Fail(const Status& status) {
  heap_.clear();
  status_ = status;
}

void MergingIterator::BuildHeap() {
  heap_.clear();
  for (size_t i = 0; i < children_.size(); ++i) {
    if (children_[i]->Valid()) {
      heap_.push_back(i);
    } else if (!children_[i]->status().ok()) {
      Fail(children_[i]->status());
      return;
    }
  }
  std::ranges::make_heap(
      heap_, [this](size_t a, size_t b) { return ComesAfter(a, b); });
}

void MergingIterator::SeekToFirst() {
  if (!status_.ok()) {
    return;
  }
  for (const auto& child : children_) {
    child->SeekToFirst();
  }
  BuildHeap();
}

void MergingIterator::Seek(std::string_view target) {
  if (!status_.ok()) {
    return;
  }
  for (const auto& child : children_) {
    child->Seek(target);
  }
  BuildHeap();
}

void MergingIterator::Next() {
  assert(Valid());
  const auto comes_after = [this](size_t a, size_t b) {
    return ComesAfter(a, b);
  };
  // Take the current child out of the heap while its key changes.
  std::ranges::pop_heap(heap_, comes_after);
  Iterator& child = *children_[heap_.back()];
  child.Next();
  if (child.Valid()) {
    std::ranges::push_heap(heap_, comes_after);
    return;
  }
  heap_.pop_back();
  if (!child.status().ok()) {
    Fail(child.status());
  }
}

}  // namespace sediment
