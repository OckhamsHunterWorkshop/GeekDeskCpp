#include "ui/drag_drop.hpp"

#include "core/utf8.hpp"
#include "platform/com_ptr.hpp"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cstdint>
#include <unordered_set>

namespace geekdesk::ui {

namespace {

CLIPFORMAT GetShellIdListFormat() noexcept {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
    return cf;
}

struct PidlGuard {
    PIDLIST_ABSOLUTE pidl = nullptr;
    ~PidlGuard() {
        if (pidl != nullptr) {
            ILFree(pidl);
        }
    }
};

struct CoTaskMemStrGuard {
    PWSTR ptr = nullptr;
    ~CoTaskMemStrGuard() {
        if (ptr != nullptr) {
            CoTaskMemFree(ptr);
        }
    }
};

} // namespace

ExternalDropTarget::ExternalDropTarget(DropTargetCallbacks callbacks)
    : callbacks_(std::move(callbacks)) {}

HRESULT STDMETHODCALLTYPE ExternalDropTarget::QueryInterface(REFIID riid, void** ppvObject) {
    if (ppvObject == nullptr) {
        return E_POINTER;
    }
    if (riid == IID_IUnknown || riid == IID_IDropTarget) {
        *ppvObject = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    *ppvObject = nullptr;
    return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE ExternalDropTarget::AddRef() {
    return ++refCount_;
}

ULONG STDMETHODCALLTYPE ExternalDropTarget::Release() {
    const ULONG next = --refCount_;
    if (next == 0) {
        delete this;
    }
    return next;
}

bool ExternalDropTarget::HasSupportedDropFormat(IDataObject* pDataObj) {
    if (pDataObj == nullptr) {
        return false;
    }
    FORMATETC hdropFmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if (SUCCEEDED(pDataObj->QueryGetData(&hdropFmt))) {
        return true;
    }
    const CLIPFORMAT cfShellIdList = GetShellIdListFormat();
    if (cfShellIdList != 0) {
        FORMATETC cidaFmt{cfShellIdList, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (SUCCEEDED(pDataObj->QueryGetData(&cidaFmt))) {
            return true;
        }
    }
    return false;
}

std::vector<DroppedEntry> ExternalDropTarget::ExtractEntriesFromCida(const void* cidaBytes,
                                                                     std::size_t byteSize) {
    std::vector<DroppedEntry> out;
    if (cidaBytes == nullptr || byteSize < sizeof(CIDA)) {
        return out;
    }
    const auto* cida = static_cast<const CIDA*>(cidaBytes);
    if (cida->cidl == 0) {
        return out;
    }
    const std::size_t count = static_cast<std::size_t>(cida->cidl);
    if (count > (byteSize / sizeof(UINT))) {
        return out;
    }
    const std::size_t headerSize = sizeof(UINT) + (count + 1u) * sizeof(UINT);
    if (headerSize > byteSize || static_cast<std::size_t>(cida->aoffset[0]) >= byteSize) {
        return out;
    }

    const auto* base = static_cast<const std::uint8_t*>(cidaBytes);
    const auto* parentPidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(base + cida->aoffset[0]);

    std::unordered_set<std::string> seenFs;
    std::unordered_set<std::string> seenVirtual;
    out.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t offset = static_cast<std::size_t>(cida->aoffset[i + 1]);
        if (offset >= byteSize) {
            continue;
        }
        const auto* childPidl = reinterpret_cast<PCUIDLIST_RELATIVE>(base + offset);
        PidlGuard fullPidl{ILCombine(parentPidl, childPidl)};
        if (fullPidl.pidl == nullptr) {
            continue;
        }

        platform::ComPtr<IShellItem> item;
        if (FAILED(SHCreateItemFromIDList(fullPidl.pidl,
                                          IID_PPV_ARGS(item.ReleaseAndGetAddressOf()))) ||
            !item) {
            continue;
        }

        CoTaskMemStrGuard rawFs;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawFs.ptr)) &&
            rawFs.ptr != nullptr && rawFs.ptr[0] != L'\0') {
            std::filesystem::path fsPath(rawFs.ptr);
            const std::string key = core::utf8::ToLowerAscii(core::utf8::PathToUtf8(fsPath));
            if (seenFs.insert(key).second) {
                out.push_back(DroppedEntry{false, std::move(fsPath), {}, {}});
            }
            continue;
        }

        CoTaskMemStrGuard rawParsing;
        if (FAILED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &rawParsing.ptr)) ||
            rawParsing.ptr == nullptr || rawParsing.ptr[0] == L'\0') {
            continue;
        }
        std::string parsingPath = core::utf8::WideToUtf8(rawParsing.ptr);
        if (parsingPath.empty()) {
            continue;
        }
        const std::string virtualKey = core::utf8::ToLowerAscii(parsingPath);
        if (!seenVirtual.insert(virtualKey).second) {
            continue;
        }

        std::string displayName;
        CoTaskMemStrGuard rawDisplay;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &rawDisplay.ptr)) &&
            rawDisplay.ptr != nullptr && rawDisplay.ptr[0] != L'\0') {
            displayName = core::utf8::WideToUtf8(rawDisplay.ptr);
        }
        if (displayName.empty()) {
            displayName = parsingPath;
        }
        out.push_back(DroppedEntry{true, {}, std::move(parsingPath), std::move(displayName)});
    }
    return out;
}

std::vector<DroppedEntry> ExternalDropTarget::ExtractDroppedEntries(IDataObject* pDataObj) {
    std::vector<DroppedEntry> out;
    if (pDataObj == nullptr) {
        return out;
    }

    std::unordered_set<std::string> seenFs;
    std::unordered_set<std::string> seenVirtual;

    FORMATETC hdropFmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM hdropStg{};
    if (SUCCEEDED(pDataObj->GetData(&hdropFmt, &hdropStg))) {
        if (HDROP hDrop = static_cast<HDROP>(GlobalLock(hdropStg.hGlobal)); hDrop != nullptr) {
            const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFFu, nullptr, 0);
            out.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                if (len == 0) {
                    continue;
                }
                std::wstring pathBuf(len + 1, L'\0');
                if (DragQueryFileW(hDrop, i, pathBuf.data(), len + 1) > 0) {
                    pathBuf.resize(len);
                    std::filesystem::path fsPath(std::move(pathBuf));
                    const std::string key =
                        core::utf8::ToLowerAscii(core::utf8::PathToUtf8(fsPath));
                    if (seenFs.insert(key).second) {
                        out.push_back(DroppedEntry{false, std::move(fsPath), {}, {}});
                    }
                }
            }
            GlobalUnlock(hdropStg.hGlobal);
        }
        ReleaseStgMedium(&hdropStg);
    }

    const CLIPFORMAT cfShellIdList = GetShellIdListFormat();
    if (cfShellIdList != 0) {
        FORMATETC cidaFmt{cfShellIdList, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM cidaStg{};
        if (SUCCEEDED(pDataObj->GetData(&cidaFmt, &cidaStg))) {
            if (cidaStg.hGlobal != nullptr) {
                const SIZE_T bytes = GlobalSize(cidaStg.hGlobal);
                if (const void* locked = GlobalLock(cidaStg.hGlobal); locked != nullptr) {
                    auto cidaEntries =
                        ExtractEntriesFromCida(locked, static_cast<std::size_t>(bytes));
                    for (auto& entry : cidaEntries) {
                        if (entry.isVirtualShellItem) {
                            const std::string key = core::utf8::ToLowerAscii(entry.parsingPath);
                            if (seenVirtual.insert(key).second) {
                                out.push_back(std::move(entry));
                            }
                        } else if (!entry.filePath.empty()) {
                            const std::string key =
                                core::utf8::ToLowerAscii(core::utf8::PathToUtf8(entry.filePath));
                            if (seenFs.insert(key).second) {
                                out.push_back(std::move(entry));
                            }
                        }
                    }
                    GlobalUnlock(cidaStg.hGlobal);
                }
            }
            ReleaseStgMedium(&cidaStg);
        }
    }

    return out;
}

HRESULT STDMETHODCALLTYPE ExternalDropTarget::DragEnter(IDataObject* pDataObj,
                                                        DWORD grfKeyState,
                                                        POINTL pt,
                                                        DWORD* pdwEffect) {
    hasFiles_ = HasSupportedDropFormat(pDataObj);
    return DragOver(grfKeyState, pt, pdwEffect);
}

HRESULT STDMETHODCALLTYPE ExternalDropTarget::DragOver(DWORD, POINTL pt, DWORD* pdwEffect) {
    if (pdwEffect == nullptr) {
        return E_POINTER;
    }
    const DWORD allowed = *pdwEffect;
    if (!hasFiles_) {
        *pdwEffect = DROPEFFECT_NONE;
        return S_OK;
    }
    const POINT screenPt{pt.x, pt.y};
    DWORD desiredEffect = DROPEFFECT_LINK;
    const bool accepted = callbacks_.onHover ? callbacks_.onHover(screenPt, allowed, desiredEffect)
                                             : false;
    if (!accepted) {
        *pdwEffect = DROPEFFECT_NONE;
        return S_OK;
    }
    DWORD masked = desiredEffect & allowed;
    if (masked == DROPEFFECT_NONE) {
        if ((allowed & DROPEFFECT_LINK) != 0) {
            masked = DROPEFFECT_LINK;
        } else if ((allowed & DROPEFFECT_COPY) != 0) {
            masked = DROPEFFECT_COPY;
        } else if ((allowed & DROPEFFECT_MOVE) != 0) {
            masked = DROPEFFECT_MOVE;
        }
    }
    *pdwEffect = masked;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ExternalDropTarget::DragLeave() {
    hasFiles_ = false;
    if (callbacks_.onLeave) {
        callbacks_.onLeave();
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE ExternalDropTarget::Drop(IDataObject* pDataObj,
                                                   DWORD,
                                                   POINTL pt,
                                                   DWORD* pdwEffect) {
    if (pdwEffect == nullptr) {
        return E_POINTER;
    }
    if (handlingDrop_ || !hasFiles_) {
        *pdwEffect = DROPEFFECT_NONE;
        return S_OK;
    }

    handlingDrop_ = true;
    const auto entries = ExtractDroppedEntries(pDataObj);
    const POINT screenPt{pt.x, pt.y};
    if (!entries.empty() && callbacks_.onDrop) {
        callbacks_.onDrop(screenPt, entries);
        *pdwEffect = DROPEFFECT_LINK;
    } else {
        *pdwEffect = DROPEFFECT_NONE;
    }
    hasFiles_ = false;
    if (callbacks_.onLeave) {
        callbacks_.onLeave();
    }
    handlingDrop_ = false;
    return S_OK;
}

} // namespace geekdesk::ui
