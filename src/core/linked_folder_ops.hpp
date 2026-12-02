#pragma once

#include "core/models.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace geekdesk::core {

enum class EntryNameValidation {
    Ok = 0,
    Empty,
    DotOrDotDot,
    TrailingDotOrSpace,
    InvalidChars,
    ReservedDeviceName,
};

enum class TileDropZone {
    ReorderBefore = 0,
    MoveIntoFolder = 1,
    ReorderAfter = 2,
};

struct PhysicalEntryRef {
    std::filesystem::path path;
    bool isDirectory = false;
    bool isFromLnkPath = false;
};

struct RenameDialogSeed {
    std::string initialUtf8;
    int selectEndUtf16 = -1;
    std::string preservedExtension;
};

struct RenameResolution {
    EntryNameValidation validation = EntryNameValidation::Empty;
    std::string finalFileNameUtf8;
    bool sameName = false;
    bool caseOnlyChange = false;
};

/// Validate a single Windows file or folder name (no path separators, reserved names, or trailing dots).
[[nodiscard]] EntryNameValidation ValidateWindowsEntryName(std::string_view rawUtf8);

/// Prepare initial text and selection span (UTF-16 code units for Win32 EDIT EM_SETSEL) when renaming.
/// - Shortcuts (.lnk/.url) hide extension and preserve it automatically.
/// - Regular files with extensions show full filename with only the stem selected.
/// - Folders and extensionless files select the full name.
[[nodiscard]] RenameDialogSeed BuildRenameDialogSeed(const std::filesystem::path& entryPath,
                                                     bool isDir);

/// Resolve and validate user input from a rename dialog against the existing disk entry path.
[[nodiscard]] RenameResolution ResolveRenamedEntryFileName(const std::filesystem::path& oldPath,
                                                           bool isDir,
                                                           std::string_view userInputUtf8);

/// Return true if srcPath can safely be moved into dstFolderPath
/// (rejects self-drop, moving a directory into its own descendant, and no-op same-parent moves).
[[nodiscard]] bool CanMoveIntoFolder(const std::filesystem::path& srcPath,
                                     const std::filesystem::path& dstFolderPath);

/// Suggest a non-conflicting folder name inside parentDir (e.g. "New Folder", "New Folder (2)").
[[nodiscard]] std::string SuggestNewFolderName(const std::filesystem::path& parentDir,
                                               std::string_view baseNameUtf8);

/// Resolve the real disk file or folder represented by a LaunchItem (prefers lnkPath over targetPath
/// so shortcut entries operate on the .lnk/.url file itself rather than an installed app binary).
[[nodiscard]] std::optional<PhysicalEntryRef> ResolvePhysicalDiskEntry(const LaunchItem& item);

/// Decide whether renaming a Manual-group item should rename the underlying disk file/folder
/// (true for folders, .lnk/.url shortcuts, archived items, and documents; false for raw external .exe/.dll).
[[nodiscard]] bool ShouldRenameOnDiskInManualGroup(
    const PhysicalEntryRef& entry,
    const std::optional<std::filesystem::path>& archiveRoot);

/// Classify horizontal cursor position across a folder tile into left reorder edge,
/// center move-into-folder zone (~56%), or right reorder edge.
[[nodiscard]] TileDropZone ClassifyFolderTileDropZone(float cursorXDip,
                                                      float tileLeftDip,
                                                      float tileRightDip) noexcept;

} // namespace geekdesk::core
