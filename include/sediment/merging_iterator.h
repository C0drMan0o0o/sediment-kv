#pragma once

#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

#include "sediment/block_reader.h"
#include "sediment/iterator.h"
#include "sediment/status.h"

namespace sediment {

// Merges the entries of several iterators into one ordered sequence. Every
// child must be ordered by `comparator`. No entry is dropped: children holding
// equal keys give one entry each, in the order the children were passed.
//
// If any child fails, iteration stops with its error, even if other children
// have entries left. Carrying on without it could expose a version of a key
// that the failed child would have hidden.
class MergingIterator final : public Iterator {
 public:
  MergingIterator(KeyComparator comparator,
                  std::vector<std::unique_ptr<Iterator>> children);

  bool Valid() const override { return !heap_.empty(); }
  const Status& status() const override { return status_; }

  void SeekToFirst() override;
  void Seek(std::string_view target) override;
  void Next() override;

  std::string_view key() const override { return Current().key(); }
  std::string_view value() const override { return Current().value(); }

 private:
  Iterator& Current() const { return *children_[heap_.front()]; }
  // Heap order: true if child `a`'s entry comes after child `b`'s.
  bool ComesAfter(size_t a, size_t b) const;
  // Rebuild the heap once every child has been repositioned.
  void BuildHeap();
  void Fail(const Status& status);

  KeyComparator comparator_;
  std::vector<std::unique_ptr<Iterator>> children_;
  // Indices of the valid children, as a heap with the smallest key in front.
  std::vector<size_t> heap_;
  Status status_;
};

}  // namespace sediment
