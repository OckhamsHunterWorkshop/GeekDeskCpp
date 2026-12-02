#include "core/linked_folder_ops.hpp"

#include "core/desktop_archive_policy.hpp"
#include "core/utf8.hpp"

#include <windows.h>

#include <array>
#include <string>
#include <string_view>
#include <system_error>

namespace geekdesk::core {

namespace {

bool EqualsOrdinalIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool IsReservedDeviceName(std::wstring_view name) noexcept {
    if (name.empty()) {
        return false;
    }
    const std::size_t dotPos = name.find(L'.');
    const std::wstring_view stem =
        (dotPos == std::wstring_view::npos) ? name : name.substr(0, dotPos);
    constexpr std::array<std::wstring_view, 22> kReserved = {
        L"CON",  L"PRN",  L"AUX",  L"NUL",  L"COM1", L"COM2", L"COM3", L"COM4",
        L"COM5", L"COM6", L"COM7", L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3",
        L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9",
    };
    for (const auto r : kReserved) {
        if (EqualsOrdinalIgnoreCase(stem, r)) {
            return true;
        }
    }
    return false;
}

bool EndsWithIgnoreCase(std::string_view text, std::string_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::string textTail = utf8::ToLowerAscii(text.substr(text.size() - suffix.size()));
    const std::string suffixLower = utf8::ToLowerAscii(suffix);
    return textTail == suffixLower;
}

} // namespace

EntryNameValidation ValidateWindowsEntryName(std::string_view rawUtf8) {
    const std::string_view trimmed = utf8::TrimAscii(rawUtf8);
    if (trimmed.empty()) {
        return EntryNameValidation::Empty;
    }
    if (trimmed == "." || trimmed == "..") {
        return EntryNameValidation::DotOrDotDot;
    }
    if (trimmed.back() == '.') {
        return EntryNameValidation::TrailingDotOrSpace;
    }

    for (const unsigned char ch : trimmed) {
        if (ch < 0x20u || ch == '<' || ch == '>' || ch == ':' || ch == '"' || ch == '/' ||
            ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
            return EntryNameValidation::InvalidChars;
        }
    }

    const std::wstring wide = utf8::Utf8ToWide(trimmed);
    if (wide.empty()) {
        return EntryNameValidation::Empty;
    }
    if (IsReservedDeviceName(wide)) {
        return EntryNameValidation::ReservedDeviceName;
    }
    return EntryNameValidation::Ok;
}

RenameDialogSeed BuildRenameDialogSeed(const std::filesystem::path& entryPath, bool isDir) {
    RenameDialogSeed seed;
    const std::wstring fileNameW = entryPath.filename().wstring();
    if (isDir) {
        seed.initialUtf8 = utf8::WideToUtf8(fileNameW);
        seed.selectEndUtf16 = -1;
        return seed;
    }

    const std::wstring extW = entryPath.extension().wstring();
    const std::wstring stemW = entryPath.stem().wstring();
    const std::string extLower = utf8::ToLowerAscii(utf8::WideToUtf8(extW));
    if ((extLower == ".lnk" || extLower == ".url") && !stemW.empty()) {
        seed.initialUtf8 = utf8::WideToUtf8(stemW);
        seed.selectEndUtf16 = -1;
        seed.preservedExtension = utf8::WideToUtf8(extW);
        return seed;
    }

    seed.initialUtf8 = utf8::WideToUtf8(fileNameW);
    if (!stemW.empty() && !extW.empty() && stemW.size() < fileNameW.size()) {
        seed.selectEndUtf16 = static_cast<int>(stemW.size());
    } else {
        seed.selectEndUtf16 = -1;
    }
    return seed;
}

RenameResolution ResolveRenamedEntryFileName(const std::filesystem::path& oldPath,
                                             bool isDir,
                                             std::string_view userInputUtf8) {
    RenameResolution res;
    const std::string_view trimmed = utf8::TrimAscii(userInputUtf8);
    const EntryNameValidation baseVal = ValidateWindowsEntryName(trimmed);
    if (baseVal != EntryNameValidation::Ok) {
        res.validation = baseVal;
        return res;
    }

    const RenameDialogSeed seed = BuildRenameDialogSeed(oldPath, isDir);
    std::string finalUtf8(trimmed);
    if (!seed.preservedExtension.empty() &&
        !EndsWithIgnoreCase(finalUtf8, seed.preservedExtension)) {
        finalUtf8 += seed.preservedExtension;
        const EntryNameValidation fullVal = ValidateWindowsEntryName(finalUtf8);
        if (fullVal != EntryNameValidation::Ok) {
            res.validation = fullVal;
            return res;
        }
    }

    res.validation = EntryNameValidation::Ok;
    res.finalFileNameUtf8 = std::move(finalUtf8);

    const std::wstring oldFileW = oldPath.filename().wstring();
    const std::wstring newFileW = utf8::Utf8ToWide(res.finalFileNameUtf8);
    res.sameName = (oldFileW == newFileW);
    res.caseOnlyChange = (!res.sameName && EqualsOrdinalIgnoreCase(oldFileW, newFileW));
    return res;
}

bool CanMoveIntoFolder(const std::filesystem::path& srcPath,
                       const std::filesystem::path& dstFolderPath) {
    const std::filesystem::path cleanSrc = utf8::NormalizeWindowsPathInput(srcPath.wstring());
    const std::filesystem::path cleanDst = utf8::NormalizeWindowsPathInput(dstFolderPath.wstring());
    if (cleanSrc.empty() || cleanDst.empty()) {
        return false;
    }

    if (IsPathEqualOrUnder(cleanDst, cleanSrc)) {
        return false;
    }

    const std::filesystem::path srcParent = cleanSrc.parent_path();
    if (!srcParent.empty() && IsPathEqualOrUnder(srcParent, cleanDst) &&
        IsPathEqualOrUnder(cleanDst, srcParent)) {
        return false;
    }
    return true;
}

std::string SuggestNewFolderName(const std::filesystem::path& parentDir,
                                 std::string_view baseNameUtf8) {
    const std::string_view trimmed = utf8::TrimAscii(baseNameUtf8);
    const std::string base = trimmed.empty() ? std::string("New Folder") : std::string(trimmed);
    if (parentDir.empty()) {
        return base;
    }

    std::error_code ec;
    if (!std::filesystem::exists(parentDir / utf8::PathFromUtf8(base), ec)) {
        return base;
    }

    for (int i = 2; i <= 999; ++i) {
        std::string candidate = base + " (" + std::to_string(i) + ")";
        if (!std::filesystem::exists(parentDir / utf8::PathFromUtf8(candidate), ec)) {
            return candidate;
        }
    }
    return base;
}

std::optional<PhysicalEntryRef> ResolvePhysicalDiskEntry(const LaunchItem& item) {
    std::error_code ec;
    if (item.lnkPath.has_value() && !item.lnkPath->empty()) {
        const std::filesystem::path lnkFs =
            utf8::NormalizeWindowsPathInput(utf8::Utf8ToWide(*item.lnkPath));
        if (!lnkFs.empty() && std::filesystem::exists(lnkFs, ec)) {
            PhysicalEntryRef ref;
            ref.path = lnkFs;
            ref.isDirectory = std::filesystem::is_directory(lnkFs, ec);
            ref.isFromLnkPath = true;
            return ref;
        }
    }

    if (item.kind == ItemKind::File || item.kind == ItemKind::Folder) {
        const std::filesystem::path targetFs =
            utf8::NormalizeWindowsPathInput(utf8::Utf8ToWide(item.targetPath));
        if (!targetFs.empty() && std::filesystem::exists(targetFs, ec)) {
            PhysicalEntryRef ref;
            ref.path = targetFs;
            ref.isDirectory = (item.kind == ItemKind::Folder) ||
                              std::filesystem::is_directory(targetFs, ec);
            ref.isFromLnkPath = false;
            return ref;
        }
    }
    return std::nullopt;
}

bool ShouldRenameOnDiskInManualGroup(const PhysicalEntryRef& entry,
                                     const std::optional<std::filesystem::path>& archiveRoot) {
    if (entry.isDirectory || entry.isFromLnkPath) {
        return true;
    }
    if (archiveRoot.has_value() && !archiveRoot->empty() &&
        IsPathEqualOrUnder(entry.path, *archiveRoot)) {
        return true;
    }
    const std::string extLower = utf8::ToLowerAscii(utf8::PathToUtf8(entry.path.extension()));
    if (extLower == ".lnk" || extLower == ".url") {
        return true;
    }
    if (extLower == ".exe" || extLower == ".msi" || extLower == ".dll" || extLower == ".sys" ||
        extLower == ".com" || extLower == ".scr") {
        return false;
    }
    return true;
}

TileDropZone ClassifyFolderTileDropZone(float cursorXDip,
                                        float tileLeftDip,
                                        float tileRightDip) noexcept {
    const float width = tileRightDip - tileLeftDip;
    if (width <= 1.0f) {
        return TileDropZone::MoveIntoFolder;
    }
    const float edge = width * 0.22f;
    if (cursorXDip < tileLeftDip + edge) {
        return TileDropZone::ReorderBefore;
    }
    if (cursorXDip > tileRightDip - edge) {
        return TileDropZone::ReorderAfter;
    }
    return TileDropZone::MoveIntoFolder;
}

} // namespace geekdesk::core
