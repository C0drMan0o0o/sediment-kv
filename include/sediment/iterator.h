#pragma once

#include <string_view>

#include "sediment/status.h"

namespace sediment {

// Ordered forward iteration over key/value pairs, whatever they are stored in.
// Starts invalid; position it with SeekToFirst or Seek.
//
// Check status() after Valid() turns false: iteration stops either at the end
// (OK) or at an error, and an error is sticky. Movable at most, not copyable.
// Single-threaded.
class Iterator {
 public:
  virtual ~Iterator() = default;
  Iterator(const Iterator&) = delete;
  Iterator& operator=(const Iterator&) = delete;

  virtual bool Valid() const = 0;
  virtual const Status& status() const = 0;

  // Position at the first entry.
  virtual void SeekToFirst() = 0;
  // Position at the first entry whose key is >= `target`, which must not view
  // this iterator's key() or value(): moving may free them.
  virtual void Seek(std::string_view target) = 0;
  // Advance to the next entry. Requires Valid().
  virtual void Next() = 0;

  // Both views stay valid until the next call that moves the iterator.
  // Requires Valid().
  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;

 protected:
  Iterator() = default;
  // For subclasses that are movable; moving through a base reference would
  // slice.
  Iterator(Iterator&&) = default;
  Iterator& operator=(Iterator&&) = default;
};

}  // namespace sediment
