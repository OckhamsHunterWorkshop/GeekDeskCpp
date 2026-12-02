#include "platform/shell_file_ops.hpp"

#include "core/utf8.hpp"
#include "platform/com_ptr.hpp"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cstdio>
#include <system_error>

namespace geekdesk::platform {

namespace {

std::filesystem::path ExtractShellItemPath(IShellItem* item) {
    if (item == nullptr) {
        return {};
    }
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || raw == nullptr) {
        return {};
    }
    std::filesystem::path out(raw);
    CoTaskMemFree(raw);
    return out.make_preferred();
}

std::string FormatHresultError(const char* prefix, HRESULT hr) {
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "%s (HRESULT 0x%08lX)", prefix, static_cast<unsigned long>(hr));
    return std::string(buf);
}

class SingleEntryOpSink final : public IFileOperationProgressSink {
public:
    bool hasNewResult = false;
    HRESULT newHr = S_OK;
    std::filesystem::path newPath;

    bool hasRenameResult = false;
    HRESULT renameHr = S_OK;
    std::filesystem::path renamedPath;

    bool hasDeleteResult = false;
    HRESULT deleteHr = S_OK;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == IID_IFileOperationProgressSink) {
            *ppv = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        return 1;
    }

    HRESULT STDMETHODCALLTYPE StartOperations() override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD,
                                             IShellItem*,
                                             LPCWSTR pszNewName,
                                             HRESULT hrRename,
                                             IShellItem* psiNewlyCreated) override {
        hasRenameResult = true;
        renameHr = hrRename;
        if (SUCCEEDED(hrRename)) {
            renamedPath = ExtractShellItemPath(psiNewlyCreated);
            if (renamedPath.empty() && pszNewName != nullptr && pszNewName[0] != L'\0') {
                renamedPath = std::filesystem::path(pszNewName);
            }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT,
                                           IShellItem*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT,
                                           IShellItem*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD, IShellItem*) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD,
                                             IShellItem*,
                                             HRESULT hrDelete,
                                             IShellItem*) override {
        hasDeleteResult = true;
        deleteHr = hrDelete;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD,
                                          IShellItem* psiDestinationFolder,
                                          LPCWSTR pszNewName,
                                          LPCWSTR,
                                          DWORD,
                                          HRESULT hrNew,
                                          IShellItem* psiNewItem) override {
        hasNewResult = true;
        newHr = hrNew;
        if (SUCCEEDED(hrNew)) {
            newPath = ExtractShellItemPath(psiNewItem);
            if (newPath.empty() && pszNewName != nullptr && pszNewName[0] != L'\0') {
                const std::filesystem::path parent = ExtractShellItemPath(psiDestinationFolder);
                if (!parent.empty()) {
                    newPath = (parent / pszNewName).make_preferred();
                }
            }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResetTimer() override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE PauseTimer() override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override {
        return S_OK;
    }
};

bool CreateConfiguredFileOperation(HWND ownerHwnd, DWORD flags, ComPtr<IFileOperation>& outOp) {
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(outOp.ReleaseAndGetAddressOf()))) ||
        !outOp) {
        return false;
    }
    if (ownerHwnd != nullptr) {
        (void)outOp->SetOwnerWindow(ownerHwnd);
    }
    (void)outOp->SetOperationFlags(flags);
    return true;
}

} // namespace

ShellEntryOpResult CreateFolderWithShellOperation(HWND ownerHwnd,
                                                 const std::filesystem::path& parentDir,
                                                 std::wstring_view folderName) {
    ShellEntryOpResult out;
    const std::filesystem::path normParent =
        core::utf8::NormalizeWindowsPathInput(parentDir.wstring());
    std::error_code ec;
    if (normParent.empty() || !std::filesystem::is_directory(normParent, ec) ||
        folderName.empty()) {
        out.error = "Parent directory does not exist";
        return out;
    }

    ComPtr<IFileOperation> fileOp;
    DWORD flags = FOF_ALLOWUNDO | FOF_SILENT;
#ifdef FOFX_SHOWELEVATIONPROMPT
    flags |= FOFX_SHOWELEVATIONPROMPT;
#endif
    if (!CreateConfiguredFileOperation(ownerHwnd, flags, fileOp)) {
        out.error = "Failed to initialize Shell file operation";
        return out;
    }

    ComPtr<IShellItem> parentItem;
    if (FAILED(SHCreateItemFromParsingName(normParent.c_str(), nullptr,
                                           IID_PPV_ARGS(parentItem.ReleaseAndGetAddressOf()))) ||
        !parentItem) {
        out.error = "Failed to resolve parent directory shell item";
        return out;
    }

    const std::wstring nameBuf(folderName);
    SingleEntryOpSink sink;
    const HRESULT hrQueue = fileOp->NewItem(parentItem.Get(), FILE_ATTRIBUTE_DIRECTORY,
                                            nameBuf.c_str(), nullptr, &sink);
    if (FAILED(hrQueue)) {
        out.error = FormatHresultError("NewItem failed", hrQueue);
        return out;
    }

    const HRESULT hrPerf = fileOp->PerformOperations();
    BOOL aborted = FALSE;
    (void)fileOp->GetAnyOperationsAborted(&aborted);
    if (aborted != FALSE) {
        out.canceled = true;
        out.error = "Operation canceled";
        return out;
    }

    const HRESULT effectiveHr = sink.hasNewResult ? sink.newHr : hrPerf;
    if (FAILED(effectiveHr)) {
        out.error = FormatHresultError("Create folder failed", effectiveHr);
        return out;
    }

    out.finalPath = sink.newPath.empty() ? (normParent / nameBuf).make_preferred() : sink.newPath;
    out.ok = std::filesystem::is_directory(out.finalPath, ec);
    if (!out.ok) {
        out.error = "Folder was not created on disk";
    }
    return out;
}

ShellEntryOpResult RenameEntryWithShellOperation(HWND ownerHwnd,
                                                 const std::filesystem::path& targetPath,
                                                 std::wstring_view newFileName) {
    ShellEntryOpResult out;
    const std::filesystem::path normTarget =
        core::utf8::NormalizeWindowsPathInput(targetPath.wstring());
    std::error_code ec;
    if (normTarget.empty() || !std::filesystem::exists(normTarget, ec) || newFileName.empty()) {
        out.error = "Source file or folder does not exist";
        return out;
    }

    ComPtr<IFileOperation> fileOp;
    DWORD flags = FOF_ALLOWUNDO | FOF_SILENT;
#ifdef FOFX_SHOWELEVATIONPROMPT
    flags |= FOFX_SHOWELEVATIONPROMPT;
#endif
    if (!CreateConfiguredFileOperation(ownerHwnd, flags, fileOp)) {
        out.error = "Failed to initialize Shell file operation";
        return out;
    }

    ComPtr<IShellItem> srcItem;
    if (FAILED(SHCreateItemFromParsingName(normTarget.c_str(), nullptr,
                                           IID_PPV_ARGS(srcItem.ReleaseAndGetAddressOf()))) ||
        !srcItem) {
        out.error = "Failed to resolve target shell item";
        return out;
    }

    const std::wstring newNameBuf(newFileName);
    SingleEntryOpSink sink;
    const HRESULT hrQueue = fileOp->RenameItem(srcItem.Get(), newNameBuf.c_str(), &sink);
    if (FAILED(hrQueue)) {
        out.error = FormatHresultError("RenameItem failed", hrQueue);
        return out;
    }

    const HRESULT hrPerf = fileOp->PerformOperations();
    BOOL aborted = FALSE;
    (void)fileOp->GetAnyOperationsAborted(&aborted);
    if (aborted != FALSE) {
        out.canceled = true;
        out.error = "Operation canceled";
        return out;
    }

    const HRESULT effectiveHr = sink.hasRenameResult ? sink.renameHr : hrPerf;
    if (FAILED(effectiveHr)) {
        out.error = FormatHresultError("Rename failed", effectiveHr);
        return out;
    }

    const std::filesystem::path expectedPath =
        (normTarget.parent_path() / newNameBuf).make_preferred();
    if (!sink.renamedPath.empty() && sink.renamedPath.has_parent_path()) {
        out.finalPath = sink.renamedPath;
    } else if (!sink.renamedPath.empty()) {
        out.finalPath = (normTarget.parent_path() / sink.renamedPath).make_preferred();
    } else {
        out.finalPath = expectedPath;
    }
    out.ok = std::filesystem::exists(out.finalPath, ec);
    if (!out.ok) {
        out.error = "Renamed target not found on disk";
    }
    return out;
}

ShellEntryOpResult RecycleEntryWithShellOperation(HWND ownerHwnd,
                                                  const std::filesystem::path& targetPath) {
    ShellEntryOpResult out;
    const std::filesystem::path normTarget =
        core::utf8::NormalizeWindowsPathInput(targetPath.wstring());
    std::error_code ec;
    if (normTarget.empty() || !std::filesystem::exists(normTarget, ec)) {
        out.error = "Target file or folder does not exist";
        return out;
    }

    ComPtr<IFileOperation> fileOp;
    DWORD flags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
#ifdef FOFX_WANTNUKEWARNING
    flags |= FOFX_WANTNUKEWARNING;
#endif
#ifdef FOFX_SHOWELEVATIONPROMPT
    flags |= FOFX_SHOWELEVATIONPROMPT;
#endif
    if (!CreateConfiguredFileOperation(ownerHwnd, flags, fileOp)) {
        out.error = "Failed to initialize Shell file operation";
        return out;
    }

    ComPtr<IShellItem> srcItem;
    if (FAILED(SHCreateItemFromParsingName(normTarget.c_str(), nullptr,
                                           IID_PPV_ARGS(srcItem.ReleaseAndGetAddressOf()))) ||
        !srcItem) {
        out.error = "Failed to resolve target shell item";
        return out;
    }

    SingleEntryOpSink sink;
    const HRESULT hrQueue = fileOp->DeleteItem(srcItem.Get(), &sink);
    if (FAILED(hrQueue)) {
        out.error = FormatHresultError("DeleteItem failed", hrQueue);
        return out;
    }

    const HRESULT hrPerf = fileOp->PerformOperations();
    BOOL aborted = FALSE;
    (void)fileOp->GetAnyOperationsAborted(&aborted);
    if (aborted != FALSE) {
        out.canceled = true;
        out.error = "Operation canceled";
        return out;
    }

    const HRESULT effectiveHr = sink.hasDeleteResult ? sink.deleteHr : hrPerf;
    if (FAILED(effectiveHr)) {
        out.error = FormatHresultError("Recycle delete failed", effectiveHr);
        return out;
    }

    out.ok = !std::filesystem::exists(normTarget, ec);
    if (!out.ok) {
        out.error = "Target still exists after delete";
    }
    return out;
}

} // namespace geekdesk::platform
