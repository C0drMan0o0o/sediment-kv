#include "sediment/db_iterator.h"

#include <cassert>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sediment {
namespace {

std::vector<std::unique_ptr<Iterator>> SourceIterators(
    const MemTable& mem,
    const std::vector<std::shared_ptr<const Table>>& tables) {
  std::vector<std::unique_ptr<Iterator>> sources;
  sources.reserve(tables.size() + 1);
  sources.push_back(std::make_unique<MemTable::Iterator>(&mem));
  for (const auto& table : tables) {
    sources.push_back(std::make_unique<Table::Iterator>(table->NewIterator()));
  }
  return sources;
}

}  // namespace

DBIterator::DBIterator(std::shared_ptr<const MemTable> mem,
                       std::vector<std::shared_ptr<const Table>> tables,
                       SequenceNumber sequence)
    : mem_(std::move(mem)),
      tables_(std::move(tables)),
      merged_(CompareInternalKeys, SourceIterators(*mem_, tables_)),
      sequence_(sequence) {}

void DBIterator::FindNextLiveKey() {
  valid_ = false;
  for (; merged_.Valid(); merged_.Next()) {
    ParsedInternalKey entry;
    Status s = ParseInternalKey(merged_.key(), &entry);
    if (!s.ok()) {
      status_ = std::move(s);
      return;
    }
    if (entry.sequence > sequence_ || (has_key_ && entry.user_key == key_)) {
      continue;
    }
    // Versions sort newest first, so this one decides the key's fate.
    key_.assign(entry.user_key);
    has_key_ = true;
    if (entry.type == ValueType::kValue) {
      valid_ = true;
      return;
    }
  }
  status_ = merged_.status();
}

void DBIterator::SeekToFirst() {
  if (!status_.ok()) {
    return;
  }
  has_key_ = false;
  merged_.SeekToFirst();
  FindNextLiveKey();
}

void DBIterator::Seek(std::string_view target) {
  if (!status_.ok()) {
    return;
  }
  // No stored key is longer than kMaxKeySize, and a longer target cannot be
  // encoded. Its prefix finds the same position, except that a key equal to
  // the prefix sorts before the target and has to be passed over.
  const std::string_view prefix = target.substr(0, kMaxKeySize);
  // The same probe as MemTable::Get: it sorts before every visible version of
  // the key and after any newer one.
  std::string probe;
  AppendInternalKey(
      &probe,
      {.user_key = prefix, .sequence = sequence_, .type = ValueType::kValue});
  has_key_ = false;
  merged_.Seek(probe);
  FindNextLiveKey();
  // `target` may view the old key_, so it can only be read here if it is too
  // long to be a key.
  if (valid_ && target.size() > kMaxKeySize && key_ == prefix) {
    Next();
  }
}

void DBIterator::Next() {
  assert(Valid());
  merged_.Next();
  FindNextLiveKey();
}

}  // namespace sediment
