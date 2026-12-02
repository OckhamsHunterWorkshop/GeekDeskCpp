#pragma once

#include "core/models.hpp"

#include <cstddef>
#include <filesystem>
#include <string>

namespace geekdesk::core {

struct FolderSyncResult {
    std::size_t added = 0;
    std::size_t removed = 0;
    std::size_t preserved = 0;
    bool folderExists = false;
};

/// Derive the default LinkedFolder display name for a file or folder entry on disk.
[[nodiscard]] std::string DeriveLinkedEntryDisplayName(const std::filesystem::path& entryPath,
                                                       bool isDir);

/// Synchronize a LinkedFolder CategoryGroup against its directory on disk.
/// Preserves existing item metadata (id, launchCount, lastLaunchedAt, customIconFile, arguments)
/// matched by case-insensitive relativePath, drops deleted entries, and adds new entries.
[[nodiscard]] FolderSyncResult SyncLinkedFolderGroup(CategoryGroup& group);

} // namespace geekdesk::core
