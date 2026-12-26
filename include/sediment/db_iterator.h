#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "sediment/internal_key.h"
#include "sediment/iterator.h"
#include "sediment/memtable.h"
#include "sediment/merging_iterator.h"
#include "sediment/status.h"
#include "sediment/table_reader.h"

namespace sediment {

// Iterates over the user keys and values of a database as they were at one
// sequence number: for each key, the newest version no newer than it, unless
// that version is a tombstone. Returned by DB::NewIterator.
//
// Shares ownership of the memtable and tables, so a flush can replace the
// memtable while the iterator is in use.
class DBIterator final : public Iterator {
 public:
  DBIterator(std::shared_ptr<const MemTable> mem,
             std::vector<std::shared_ptr<const Table>> tables,
             SequenceNumber sequence);

  bool Valid() const override { return valid_; }
  const Status& status() const override { return status_; }

  void SeekToFirst() override;
  // Unlike other iterators' Seek, `target` may view this iterator's key().
  void Seek(std::string_view target) override;
  void Next() override;

  std::string_view key() const override { return key_; }
  std::string_view value() const override { return merged_.value(); }

 private:
  // From merged_'s current entry onwards, find the newest visible version of a
  // key other than the last one seen, passing over deleted keys.
  void FindNextLiveKey();

  // Declared before merged_, whose children point into them.
  std::shared_ptr<const MemTable> mem_;
  std::vector<std::shared_ptr<const Table>> tables_;
  MergingIterator merged_;
  const SequenceNumber sequence_;

  bool valid_ = false;
  // The last user key whose newest visible version was reached. Every later
  // entry for it is an older version. While Valid(), this is the current key.
  std::string key_;
  // False until a key has been seen since the last seek; an empty key_ is not
  // enough to tell, since "" is a legal user key.
  bool has_key_ = false;
  Status status_;
};

}  // namespace sediment
