#pragma once

#include <windows.h>

#include <filesystem>
#include <string>
#include <string_view>

namespace geekdesk::platform {

struct ShellEntryOpResult {
    bool ok = false;
    bool canceled = false;
    std::filesystem::path finalPath;
    std::string error;
};

/// Create a new subfolder inside parentDir via Windows IFileOperation (supports Explorer undo).
[[nodiscard]] ShellEntryOpResult CreateFolderWithShellOperation(
    HWND ownerHwnd,
    const std::filesystem::path& parentDir,
    std::wstring_view folderName);

/// Rename an existing file or folder via Windows IFileOperation (supports Explorer undo & case-only renames).
[[nodiscard]] ShellEntryOpResult RenameEntryWithShellOperation(
    HWND ownerHwnd,
    const std::filesystem::path& targetPath,
    std::wstring_view newFileName);

/// Move a file or folder into the Windows Recycle Bin via IFileOperation (with nuke warning if non-recyclable).
[[nodiscard]] ShellEntryOpResult RecycleEntryWithShellOperation(
    HWND ownerHwnd,
    const std::filesystem::path& targetPath);

} // namespace geekdesk::platform
