#include "sediment/merging_iterator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sediment/block_reader.h"
#include "sediment/iterator.h"
#include "sediment/status.h"

namespace sediment {
namespace {

using Entries = std::vector<std::pair<std::string, std::string>>;

// Iterates over sorted entries in memory. If `error` is not OK, it is reported
// in place of the end of the entries.
class VectorIterator final : public Iterator {
 public:
  explicit VectorIterator(Entries entries, Status error = Status::OK())
      : entries_(std::move(entries)),
        error_(std::move(error)),
        pos_(entries_.size()) {}

  bool Valid() const override { return pos_ < entries_.size(); }
  const Status& status() const override { return status_; }
  void SeekToFirst() override { MoveTo(0); }
  void Seek(std::string_view target) override {
    size_t pos = 0;
    while (pos < entries_.size() && entries_[pos].first < target) {
      ++pos;
    }
    MoveTo(pos);
  }
  void Next() override { MoveTo(pos_ + 1); }
  std::string_view key() const override { return entries_[pos_].first; }
  std::string_view value() const override { return entries_[pos_].second; }

 private:
  void MoveTo(size_t pos) {
    pos_ = pos;
    if (!Valid()) {
      status_ = error_;
    }
  }

  const Entries entries_;
  const Status error_;
  size_t pos_;
  Status status_;
};

MergingIterator Merge(const std::vector<Entries>& sources) {
  std::vector<std::unique_ptr<Iterator>> children;
  children.reserve(sources.size());
  for (const Entries& entries : sources) {
    children.push_back(std::make_unique<VectorIterator>(entries));
  }
  return {BytewiseCompare, std::move(children)};
}

// Every entry from the iterator's current position to the end.
Entries ScanFromHere(Iterator* it) {
  Entries out;
  for (; it->Valid(); it->Next()) {
    out.emplace_back(it->key(), it->value());
  }
  return out;
}

TEST(MergingIteratorTest, NoChildrenIsEmpty) {
  MergingIterator it = Merge({});
  EXPECT_FALSE(it.Valid());
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  it.Seek("a");
  EXPECT_FALSE(it.Valid());
  EXPECT_TRUE(it.status().ok());
}

TEST(MergingIteratorTest, StartsInvalid) {
  EXPECT_FALSE(Merge({{{"a", "1"}}}).Valid());
}

TEST(MergingIteratorTest, InterleavesChildrenInOrder) {
  MergingIterator it = Merge(
      {{{"b", "1"}, {"e", "2"}}, {}, {{"a", "3"}, {"c", "4"}, {"d", "5"}}});
  it.SeekToFirst();
  EXPECT_EQ(
      ScanFromHere(&it),
      (Entries{{"a", "3"}, {"b", "1"}, {"c", "4"}, {"d", "5"}, {"e", "2"}}));
  EXPECT_TRUE(it.status().ok());
}

TEST(MergingIteratorTest, EqualKeysAreAllReturnedInChildOrder) {
  MergingIterator it = Merge({{{"a", "first"}, {"b", "first"}},
                              {{"a", "second"}},
                              {{"a", "third"}, {"b", "third"}}});
  it.SeekToFirst();
  EXPECT_EQ(ScanFromHere(&it), (Entries{{"a", "first"},
                                        {"a", "second"},
                                        {"a", "third"},
                                        {"b", "first"},
                                        {"b", "third"}}));
}

TEST(MergingIteratorTest, SeekFindsTheFirstKeyNotLessThanTheTarget) {
  MergingIterator it = Merge({{{"b", "1"}, {"f", "2"}}, {{"d", "3"}}});
  it.Seek("c");
  EXPECT_EQ(ScanFromHere(&it), (Entries{{"d", "3"}, {"f", "2"}}));
  // An exhausted iterator can be repositioned, backwards too.
  it.Seek("b");
  EXPECT_EQ(ScanFromHere(&it), (Entries{{"b", "1"}, {"d", "3"}, {"f", "2"}}));
  it.Seek("g");
  EXPECT_FALSE(it.Valid());
  EXPECT_TRUE(it.status().ok());
}

TEST(MergingIteratorTest, MatchesSortingOnRandomInput) {
  std::mt19937 rng(301);  // NOLINT(bugprone-random-generator-seed)
  for (int round = 0; round < 50; ++round) {
    std::vector<Entries> sources(rng() % 8);
    Entries all;
    for (size_t i = 0; i < 200 && !sources.empty(); ++i) {
      const std::pair<std::string, std::string> entry(
          std::to_string(rng() % 1000), std::to_string(i));
      sources[rng() % sources.size()].push_back(entry);
    }
    for (Entries& source : sources) {
      std::ranges::stable_sort(source, {}, &Entries::value_type::first);
      all.insert(all.end(), source.begin(), source.end());
    }
    std::ranges::stable_sort(all, {}, &Entries::value_type::first);

    MergingIterator it = Merge(sources);
    it.SeekToFirst();
    EXPECT_EQ(ScanFromHere(&it), all);

    const std::string target = std::to_string(rng() % 1000);
    it.Seek(target);
    const auto from =
        std::ranges::lower_bound(all, target, {}, &Entries::value_type::first);
    EXPECT_EQ(ScanFromHere(&it), Entries(from, all.end()));
  }
}

// The failing child's entries end before the other's, so ignoring its error
// would look like a complete scan.
TEST(MergingIteratorTest, ChildErrorStopsIterationAndIsSticky) {
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(
      std::make_unique<VectorIterator>(Entries{{"a", "1"}, {"d", "2"}}));
  children.push_back(std::make_unique<VectorIterator>(
      Entries{{"b", "3"}}, Status::Corruption("damaged")));
  MergingIterator it(BytewiseCompare, std::move(children));
  it.SeekToFirst();
  EXPECT_EQ(ScanFromHere(&it), (Entries{{"a", "1"}, {"b", "3"}}));
  EXPECT_TRUE(it.status().IsCorruption());
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  it.Seek("a");
  EXPECT_FALSE(it.Valid());
  EXPECT_TRUE(it.status().IsCorruption());
}

TEST(MergingIteratorTest, ChildErrorWhilePositioningIsReported) {
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(std::make_unique<VectorIterator>(Entries{{"a", "1"}}));
  children.push_back(std::make_unique<VectorIterator>(
      Entries{}, Status::IOError("unreadable")));
  MergingIterator it(BytewiseCompare, std::move(children));
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  EXPECT_TRUE(it.status().IsIOError());
}

}  // namespace
}  // namespace sediment
