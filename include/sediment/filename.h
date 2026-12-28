#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace sediment {

// Files in a database directory are named by a number, zero-padded to six
// digits, and an extension giving their type: 000123.wal, 000045.sst. Numbers
// come from one counter, so a WAL and a table never share one.
enum class FileType : uint8_t {
  kWal,
  kTable,
  // A file being written, renamed into place once complete: 000046.tmp. One
  // found on open was left by a crash and is deleted.
  kTemp,
  // A log of changes to the set of live tables: 000047.manifest.
  kManifest,
  // A table that DB::Open found missing from a manifest whose end was damaged,
  // renamed so that it is kept: 000048.orphan. See DESIGN.md.
  kOrphan,
};

std::string WalFileName(const std::string& dbname, uint64_t number);
std::string TableFileName(const std::string& dbname, uint64_t number);
std::string TempFileName(const std::string& dbname, uint64_t number);
std::string ManifestFileName(const std::string& dbname, uint64_t number);
std::string OrphanFileName(const std::string& dbname, uint64_t number);

// The file DB::Open locks so that only one handle uses the directory.
std::string LockFileName(const std::string& dbname);

// The file that names the manifest in use.
std::string CurrentFileName(const std::string& dbname);

// Parse a numbered file name (without its directory), such as "000123.wal".
// Returns false for any other name, including LOCK and CURRENT.
bool ParseFileName(std::string_view name, uint64_t* number, FileType* type);

}  // namespace sediment
