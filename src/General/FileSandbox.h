#pragma once

#include <cstddef>
#include <string>
#include <vector>

// Path validation and sandboxed file I/O utilities.
namespace file_sandbox {

// Resolves relative path within root. Rejects absolute paths and directory traversal (../).
std::string Resolve(const std::string& root, const std::string& relative);

// Writes file atomically via temporary sibling file, OS durability sync, and rename.
// Creates missing parent directories.
bool WriteFileAtomic(const std::string& fullPath, const std::string& contents);

// Writes file atomically with rolling backups:
//   maxBackups == 0: no backup
//   maxBackups == 1: rotates previous file to <path>.bak
//   maxBackups >  1: rotates previous files to <path>.bak1 .. <path>.bakN
bool WriteFileAtomicWithBackup(const std::string& fullPath, const std::string& contents, int maxBackups = 1);

// Copies `srcFullPath` to `dstFullPath` atomically using a fixed 64 KiB streaming buffer,
// OS durability sync, optional rolling backups of `dstFullPath`, and best-effort parent-dir fsync.
// Rejects directories, missing sources, and files larger than `maxBytes`.
bool CopyFileAtomicWithBackup(const std::string& srcFullPath, const std::string& dstFullPath, int maxBackups = 1,
                              std::size_t maxBytes = 64ULL * 1024ULL * 1024ULL);

// Returns existing backup paths for `fullPath` in newest-first order (.bak, then .bak1..bakN).
std::vector<std::string> GetBackupPaths(const std::string& fullPath);

// Renames an unreadable/corrupt file to <path>.corrupt.<unix_timestamp> (with collision suffix if
// needed) so subsequent saves do not overwrite evidence. Returns the quarantined path, or empty on
// failure/missing source.
std::string QuarantineCorruptFile(const std::string& fullPath);

// Removes `fullPath`, its .tmp staging files, and all .bak/.bakN sidecars.
// Returns true if at least one file was removed and no error occurred.
bool RemoveWithSidecars(const std::string& fullPath);

}  // namespace file_sandbox
