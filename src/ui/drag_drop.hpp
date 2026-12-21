#pragma once

#include <oleidl.h>
#include <windows.h>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace geekdesk::ui {

struct DroppedEntry {
    bool isVirtualShellItem = false;
    std::filesystem::path filePath;
    std::string parsingPath;
    std::string displayName;
};

struct DropTargetCallbacks {
    std::function<bool(POINT screenPt, DWORD allowedEffects, DWORD& outEffect)> onHover;
    std::function<void()> onLeave;
    std::function<void(POINT screenPt, const std::vector<DroppedEntry>& entries)> onDrop;
};

/// Single-target OLE IDropTarget for CF_HDROP and CFSTR_SHELLIDLIST external drops
/// (supporting files, shortcuts, and Windows Shell virtual items) with re-entrancy guard.
class ExternalDropTarget final : public IDropTarget {
public:
    explicit ExternalDropTarget(DropTargetCallbacks callbacks);
    ~ExternalDropTarget() = default;

    /// Parse a CFSTR_SHELLIDLIST (CIDA) buffer into DroppedEntry items (both filesystem and
    /// virtual shell namespace entries such as Recycle Bin / This PC / Control Panel).
    [[nodiscard]] static std::vector<DroppedEntry> ExtractEntriesFromCida(const void* cidaBytes,
                                                                          std::size_t byteSize);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IDropTarget
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* pDataObj,
                                        DWORD grfKeyState,
                                        POINTL pt,
                                        DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragOver(DWORD grfKeyState,
                                       POINTL pt,
                                       DWORD* pdwEffect) override;
    HRESULT STDMETHODCALLTYPE DragLeave() override;
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* pDataObj,
                                   DWORD grfKeyState,
                                   POINTL pt,
                                   DWORD* pdwEffect) override;

private:
    static bool HasSupportedDropFormat(IDataObject* pDataObj);
    static std::vector<DroppedEntry> ExtractDroppedEntries(IDataObject* pDataObj);

    ULONG refCount_ = 1;
    DropTargetCallbacks callbacks_;
    bool hasFiles_ = false;
    bool handlingDrop_ = false;
};

} // namespace geekdesk::ui
