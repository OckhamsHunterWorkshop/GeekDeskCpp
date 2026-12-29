#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include "core/catalog_mutator.hpp"
#include "core/catalog_sorter.hpp"
#include "core/desktop_archive_policy.hpp"
#include "core/file_identity.hpp"
#include "core/folder_sync.hpp"
#include "core/hotkey_parser.hpp"
#include "core/linked_folder_ops.hpp"
#include "core/models.hpp"
#include "core/pinyin.hpp"
#include "core/placement_math.hpp"
#include "core/search_engine.hpp"
#include "core/utf8.hpp"
#include "platform/folder_watcher.hpp"
#include "storage/atomic_writer.hpp"
#include "storage/backup_manager.hpp"
#include "storage/json_codec.hpp"
#include "storage/logger.hpp"
#include "ui/drag_drop.hpp"
#include "ui/icon_crop.hpp"
#include "ui/theme_palette.hpp"

#include <shlobj.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace geekdesk::core;
using namespace geekdesk::storage;

namespace {

struct TempDirGuard {
    std::filesystem::path path;

    explicit TempDirGuard(std::string_view suffix) {
        static std::atomic<std::uint64_t> counter{0};
        const auto n = counter.fetch_add(1, std::memory_order_relaxed);
        const std::string dirName = "geekdeskcpp_test_" + std::to_string(GetCurrentProcessId()) +
                                    "_" + std::to_string(n) + "_" + std::string(suffix);
        path = std::filesystem::temp_directory_path() / utf8::PathFromUtf8(dirName);
        std::filesystem::create_directories(path);
    }

    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

} // namespace

TEST_CASE("utf8 utilities handle CJK paths, BOM stripping, codepoints, and UUID") {
    // "测试目录/元宝应用.lnk" in UTF-8
    const std::string utf8Sample =
        "\xE6\xB5\x8B\xE8\xAF\x95\xE7\x9B\xAE\xE5\xBD\x95/\xE5\x85\x83\xE5\xAE\x9D\xE5\xBA\x94\xE7\x94\xA8.lnk";
    const std::filesystem::path p = utf8::PathFromUtf8(utf8Sample);
    CHECK(utf8::PathToUtf8(p).find(".lnk") != std::string::npos);

    const std::string wideRoundTrip = utf8::WideToUtf8(utf8::Utf8ToWide(utf8Sample));
    CHECK(wideRoundTrip == utf8Sample);

    const std::string withBom = "\xEF\xBB\xBF{\"hello\":1}";
    CHECK(utf8::StripUtf8Bom(withBom) == "{\"hello\":1}");
    CHECK(utf8::StripUtf8Bom("{\"ok\":true}") == "{\"ok\":true}");

    std::size_t pos = 0;
    // "中A" -> U+4E2D, 'A'
    const std::string mixed = "\xE4\xB8\xAD" "A";
    CHECK(utf8::NextUtf8Codepoint(mixed, pos) == 0x4E2Du);
    CHECK(utf8::NextUtf8Codepoint(mixed, pos) == U'A');
    CHECK(pos == mixed.size());

    const std::string id1 = utf8::GenerateUuidV4();
    const std::string id2 = utf8::GenerateUuidV4();
    CHECK(id1.size() == 36);
    CHECK(id1[8] == '-');
    CHECK(id1[13] == '-');
    CHECK(id1 != id2);
}

TEST_CASE("pinyin lookup and key generation handle CJK, English CamelCase, and mixed text") {
    CHECK(pinyin::LookupSyllable(0x4E2D) == "zhong"); // 中
    CHECK(pinyin::LookupSyllable(0x6587) == "wen");   // 文
    CHECK(pinyin::LookupSyllable(U'A').empty());

    // "元宝" -> full: yuanbao, initials: yb
    const auto yb = pinyin::BuildPinyinKeys("\xE5\x85\x83\xE5\xAE\x9D");
    CHECK(yb.full == "yuanbao");
    CHECK(yb.initials == "yb");

    const auto vsc = pinyin::BuildPinyinKeys("Visual Studio Code");
    CHECK(vsc.full == "visualstudiocode");
    CHECK(vsc.initials == "vsc");

    const auto ds = pinyin::BuildPinyinKeys("DeepSeek Harness");
    CHECK(ds.full == "deepseekharness");
    CHECK(ds.initials == "dsh");

    // "元宝AI" -> full: yuanbaoai, initials: yba
    const auto ybai = pinyin::BuildPinyinKeys("\xE5\x85\x83\xE5\xAE\x9D" "AI");
    CHECK(ybai.full == "yuanbaoai");
    CHECK(ybai.initials == "yba");
}

TEST_CASE("hotkey parser parses valid combinations and rejects invalid inputs") {
    const auto hk1 = ParseHotKey("Ctrl+Q");
    REQUIRE(hk1.has_value());
    CHECK(hk1->modifiers == MOD_CONTROL);
    CHECK(hk1->virtualKey == 'Q');
    CHECK(hk1->normalized == "Ctrl+Q");

    const auto hk2 = ParseHotKey("  ctrl + alt + shift + space ");
    REQUIRE(hk2.has_value());
    CHECK(hk2->modifiers == (MOD_CONTROL | MOD_ALT | MOD_SHIFT));
    CHECK(hk2->virtualKey == VK_SPACE);
    CHECK(hk2->normalized == "Ctrl+Alt+Shift+Space");

    const auto hkFn = ParseHotKey("F9");
    REQUIRE(hkFn.has_value());
    CHECK(hkFn->modifiers == 0);
    CHECK(hkFn->virtualKey == VK_F9);
    CHECK(hkFn->normalized == "F9");

    const auto hkWin = ParseHotKey("Win+E");
    REQUIRE(hkWin.has_value());
    CHECK(hkWin->modifiers == MOD_WIN);
    CHECK(hkWin->virtualKey == 'E');

    CHECK_FALSE(ParseHotKey("").has_value());
    CHECK_FALSE(ParseHotKey("Ctrl+").has_value());
    CHECK_FALSE(ParseHotKey("Ctrl+Shift").has_value());
    CHECK_FALSE(ParseHotKey("Q", true).has_value());
    CHECK(ParseHotKey("Q", false).has_value());
    CHECK_FALSE(ParseHotKey("Ctrl+UnknownKey").has_value());
}

TEST_CASE("placement math aligns cursor top-left and clamps across multi-DPI monitors") {
    CHECK(DipToPhysicalPx(820.0, 96) == 820);
    CHECK(DipToPhysicalPx(820.0, 144) == 1230);
    CHECK(DipToPhysicalPx(100.0, 192) == 200);

    const PixelRect primaryWork{0, 0, 1920, 1040};
    // Inside bounds -> cursor is exact top-left
    CHECK(ComputeTopLeftClampedPosition({300, 200}, 820, 520, primaryWork) ==
          PixelPoint{300, 200});
    // Near bottom-right -> clamped so window fits cleanly inside monitor
    CHECK(ComputeTopLeftClampedPosition({1800, 900}, 820, 520, primaryWork) ==
          PixelPoint{1100, 520});
    // Left negative secondary monitor
    const PixelRect leftWork{-1920, 0, 0, 1080};
    CHECK(ComputeTopLeftClampedPosition({-1950, -20}, 820, 520, leftWork) ==
          PixelPoint{-1920, 0});
    CHECK(ComputeTopLeftClampedPosition({-200, 900}, 820, 520, leftWork) ==
          PixelPoint{-820, 560});

    CHECK(ComputeCenteredPosition(800, 500, primaryWork) == PixelPoint{560, 270});
    CHECK(ComputeGridColumns(600, 100, 16) == 5);
}

TEST_CASE("catalog sorter orders naturally and linked folder sync preserves item metadata") {
    std::vector<LaunchItem> items;
    LaunchItem a;
    a.id = "1";
    a.name = "Item 10";
    a.launchCount = 2;
    LaunchItem b;
    b.id = "2";
    b.name = "Item 2";
    b.launchCount = 15;
    LaunchItem c;
    c.id = "3";
    c.name = "Alpha";
    c.launchCount = 15;
    items.push_back(a);
    items.push_back(b);
    items.push_back(c);

    SortItems(items, SortOrder::NameAsc);
    CHECK(items[0].name == "Alpha");
    CHECK(items[1].name == "Item 2");
    CHECK(items[2].name == "Item 10");

    SortItems(items, SortOrder::LaunchCountDesc);
    CHECK(items[0].name == "Alpha");
    CHECK(items[1].name == "Item 2");
    CHECK(items[2].name == "Item 10");

    // Linked folder sync test
    TempDirGuard dir("sync");
    REQUIRE(WriteFileAtomic(dir.path / L"ToolOne.exe", "bin1").ok);
    REQUIRE(WriteFileAtomic(dir.path / L"Notes.txt", "txt").ok);
    REQUIRE(WriteFileAtomic(dir.path / L"desktop.ini", "ignored").ok);
    std::filesystem::create_directories(dir.path / L"SubFolder");

    CategoryGroup group;
    group.id = utf8::GenerateUuidV4();
    group.name = "Linked";
    group.kind = GroupKind::LinkedFolder;
    group.linkedFolderPath = utf8::PathToUtf8(dir.path);

    const FolderSyncResult r1 = SyncLinkedFolderGroup(group);
    CHECK(r1.folderExists);
    CHECK(r1.added == 3);
    CHECK(r1.removed == 0);
    CHECK(group.items.size() == 3);
    // Folders sort before files
    CHECK(group.items[0].kind == ItemKind::Folder);
    CHECK(group.items[0].name == "SubFolder");

    std::string preservedId;
    for (auto& item : group.items) {
        if (item.name == "ToolOne") {
            item.launchCount = 42;
            item.arguments = "--silent";
            item.customIconFile = "custom.png";
            preservedId = item.id;
        }
    }
    REQUIRE_FALSE(preservedId.empty());

    std::filesystem::remove(dir.path / L"Notes.txt");
    REQUIRE(WriteFileAtomic(dir.path / L"AddedApp.lnk", "lnk").ok);

    const FolderSyncResult r2 = SyncLinkedFolderGroup(group);
    CHECK(r2.added == 1);
    CHECK(r2.removed == 1);
    CHECK(r2.preserved == 2);

    bool foundPreserved = false;
    bool foundAdded = false;
    for (const auto& item : group.items) {
        if (item.id == preservedId) {
            foundPreserved = true;
            CHECK(item.launchCount == 42);
            CHECK(item.arguments == "--silent");
            CHECK(item.customIconFile == "custom.png");
        }
        if (item.name == "AddedApp") {
            foundAdded = true;
        }
    }
    CHECK(foundPreserved);
    CHECK(foundAdded);
}

TEST_CASE("search engine matches English, Chinese pinyin initials, full pinyin, and ranks frequency") {
    CatalogDocument doc;
    CategoryGroup grp;
    grp.id = "g1";
    grp.name = "AI";

    LaunchItem i1;
    i1.id = "1";
    i1.name = "\xE8\x85\xBE\xE8\xAE\xAF\xE5\x85\x83\xE5\xAE\x9D"; // 腾讯元宝
    i1.targetPath = "C:\\Apps\\YuanBao.exe";
    i1.launchCount = 5;

    LaunchItem i2;
    i2.id = "2";
    i2.name = "Visual Studio Code";
    i2.targetPath = "C:\\Apps\\Code.exe";
    i2.launchCount = 30;

    LaunchItem i3;
    i3.id = "3";
    i3.name = "Code Blocks";
    i3.targetPath = "C:\\Apps\\CB.exe";
    i3.launchCount = 2;

    grp.items = {i1, i2, i3};
    doc.groups.push_back(grp);

    SearchEngine engine;
    engine.Rebuild(doc);
    CHECK(engine.IndexedCount() == 3);
    CHECK(engine.Search("").empty());

    const auto pyInitial = engine.Search("txyb");
    REQUIRE(pyInitial.size() == 1);
    CHECK(pyInitial[0].itemId == "1");

    const auto pyFull = engine.Search("yuanbao");
    REQUIRE(pyFull.size() == 1);
    CHECK(pyFull[0].itemId == "1");

    const auto vscMatches = engine.Search("vsc");
    REQUIRE(vscMatches.size() >= 1);
    CHECK(vscMatches[0].itemId == "2");

    const auto freq = engine.TopFrequent(2);
    REQUIRE(freq.size() == 2);
    CHECK(freq[0].itemId == "2");
    CHECK(freq[1].itemId == "1");
}

TEST_CASE("json codec round-trips Schema v1, ignores deprecated Everything field, and rejects invalid versions") {
    AppSettings s = AppSettings::CreateDefault();
    CHECK(s.behavior.doubleClickToLaunch);
    s.window.width = 900.0;
    s.window.hidePolicy = HidePolicy::OnDeactivate;
    s.activation.hotKey = "Ctrl+Alt+Space";
    s.behavior.backupRetentionDays = 14;
    s.appearance.theme = ThemeMode::Dark;
    s.appearance.backdrop = BackdropMode::Acrylic;
    s.appearance.wallpaperFileName = "bg.png";
    s.appearance.fontSize = 15;
    s.appearance.fontFamily = "Segoe UI";
    s.appearance.language = UiLanguage::EnUs;
    s.state.lastSelectedGroupId = "group-123";

    const std::string sJson = SerializeSettings(s);
    const auto sParsed = DeserializeSettings(sJson);
    REQUIRE(sParsed.ok);
    CHECK(sParsed.value.window.width == doctest::Approx(900.0));
    CHECK(sParsed.value.window.hidePolicy == HidePolicy::OnDeactivate);
    CHECK(sParsed.value.activation.hotKey == "Ctrl+Alt+Space");
    CHECK(sParsed.value.behavior.backupRetentionDays == 14);
    CHECK(sParsed.value.appearance.theme == ThemeMode::Dark);
    CHECK(sParsed.value.appearance.backdrop == BackdropMode::Acrylic);
    CHECK(sParsed.value.appearance.wallpaperFileName == "bg.png");
    CHECK(sParsed.value.appearance.fontSize == 15);
    CHECK(sParsed.value.appearance.fontFamily == "Segoe UI");
    CHECK(sParsed.value.appearance.language == UiLanguage::EnUs);
    CHECK(sParsed.value.state.lastSelectedGroupId == "group-123");

    // Deprecated enableExternalEverything field + BOM + trailing comma tolerated
    const std::string compatJson =
        "\xEF\xBB\xBF{\n"
        "  \"schemaVersion\": 1,\n"
        "  \"behavior\": {\n"
        "    \"enableExternalEverything\": true,\n"
        "    \"backupRetentionDays\": 21,\n"
        "  },\n"
        "}\n";
    const auto compatParsed = DeserializeSettings(compatJson);
    REQUIRE(compatParsed.ok);
    CHECK(compatParsed.value.behavior.backupRetentionDays == 21);

    const auto futureParsed = DeserializeSettings("{\"schemaVersion\": 99}");
    CHECK_FALSE(futureParsed.ok);

    CatalogDocument c = CatalogDocument::CreateDefault();
    LaunchItem item;
    item.id = utf8::GenerateUuidV4();
    item.name = "\xE5\x85\x83\xE5\xAE\x9D"; // 元宝
    item.kind = ItemKind::File;
    item.targetPath = "C:\\Apps\\YuanBao.exe";
    item.runAsAdmin = true;
    item.launchCount = 9;
    c.groups[0].items.push_back(item);

    const std::string cJson = SerializeCatalog(c);
    const auto cParsed = DeserializeCatalog(cJson);
    REQUIRE(cParsed.ok);
    REQUIRE(cParsed.value.groups.size() == 1);
    REQUIRE(cParsed.value.groups[0].items.size() == 1);
    CHECK(cParsed.value.groups[0].items[0].name == item.name);
    CHECK(cParsed.value.groups[0].items[0].runAsAdmin);
    CHECK(cParsed.value.groups[0].items[0].launchCount == 9);
}

TEST_CASE("atomic writer leaves no temp files and debounced writer coalesces rapid bursts") {
    TempDirGuard dir("writer");
    const std::filesystem::path target = dir.path / L"\x4E2D\x6587.json"; // 中文.json

    const WriteResult w1 = WriteFileAtomic(target, "{\"v\":1}");
    CHECK(w1.ok);
    const WriteResult w2 = WriteFileAtomic(target, "{\"v\":2}");
    CHECK(w2.ok);

    std::string content;
    std::string err;
    REQUIRE(ReadFileUtf8(target, content, err));
    CHECK(content == "{\"v\":2}");

    int fileCount = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir.path)) {
        (void)e;
        ++fileCount;
    }
    CHECK(fileCount == 1);

    const std::filesystem::path debouncedTarget = dir.path / L"debounced.json";
    {
        DebouncedFileWriter writer;
        for (int i = 1; i <= 25; ++i) {
            writer.Schedule(debouncedTarget, "{\"seq\":" + std::to_string(i) + "}",
                            std::chrono::milliseconds(40));
        }
        writer.Flush();
        CHECK(writer.CompletedWritesCount() < 10);
    }

    REQUIRE(ReadFileUtf8(debouncedTarget, content, err));
    CHECK(content == "{\"seq\":25}");
}

TEST_CASE("backup manager handles daily snapshots, corruption recovery, export/inspect/restore with rollback, and pruning") {
    TempDirGuard dir("backup");
    const std::filesystem::path dataRoot = dir.path / L"data";

    AppSettings s = AppSettings::CreateDefault();
    s.window.width = 888.0;
    CatalogDocument c = CatalogDocument::CreateDefault();
    LaunchItem item;
    item.id = utf8::GenerateUuidV4();
    item.name = "OriginalApp";
    item.targetPath = "C:\\Original.exe";
    item.launchCount = 12;
    c.groups[0].items.push_back(item);

    std::string layoutErr;
    REQUIRE(BackupManager::EnsureDataLayout(dataRoot, layoutErr));
    REQUIRE(WriteFileAtomic(dataRoot / L"settings.json", SerializeSettings(s)).ok);
    REQUIRE(WriteFileAtomic(dataRoot / L"catalog.json", SerializeCatalog(c)).ok);

    BackupManager::CreateDailyBackupsIfNeeded(dataRoot, 7);
    REQUIRE(BackupManager::FindLatestDailyBackup(dataRoot / L"backups", "catalog").has_value());

    // Export manual bundle
    const std::filesystem::path manualBundle = dir.path / L"snapshot.gdbackup";
    const auto exp = BackupManager::ExportBackupBundle(dataRoot, manualBundle);
    REQUIRE(exp.ok);

    const auto inspected = BackupManager::InspectBackupBundle(manualBundle);
    REQUIRE(inspected.ok);
    CHECK(inspected.groupCount == 1);
    CHECK(inspected.itemCount == 1);

    // Corrupt primary catalog.json and verify automatic recovery + quarantine
    REQUIRE(WriteFileAtomic(dataRoot / L"catalog.json", "{ broken json !!!").ok);
    const auto recovered = BackupManager::LoadCatalogWithRecovery(dataRoot);
    REQUIRE(recovered.ok);
    CHECK(recovered.recoveredFromBackup);
    CHECK_FALSE(recovered.quarantinedCorruptPath.empty());
    CHECK(std::filesystem::exists(recovered.quarantinedCorruptPath));
    REQUIRE(recovered.value.groups[0].items.size() == 1);
    CHECK(recovered.value.groups[0].items[0].name == "OriginalApp");

    // Mutate catalog, then restore snapshot -> verify rollback pre-restore-* snapshot created
    c.groups[0].items[0].name = "ModifiedApp";
    REQUIRE(WriteFileAtomic(dataRoot / L"catalog.json", SerializeCatalog(c)).ok);

    // Invalid restore must fail cleanly without touching primary catalog
    const std::filesystem::path badBundle = dir.path / L"bad.gdbackup";
    REQUIRE(WriteFileAtomic(badBundle, "{\"backupVersion\":999}").ok);
    CHECK_FALSE(BackupManager::RestoreBackupBundle(dataRoot, badBundle).ok);

    const auto restored = BackupManager::RestoreBackupBundle(dataRoot, manualBundle);
    REQUIRE(restored.ok);
    CHECK_FALSE(restored.rollbackSnapshotPath.empty());
    CHECK(std::filesystem::exists(restored.rollbackSnapshotPath));

    const auto afterRestore = BackupManager::LoadCatalogWithRecovery(dataRoot);
    REQUIRE(afterRestore.ok);
    CHECK(afterRestore.value.groups[0].items[0].name == "OriginalApp");

    // Verify pruning removes old daily snapshots but preserves pre-restore-*.gdbackup
    const std::filesystem::path oldDaily = dataRoot / L"backups" / L"catalog-2020-01-01.json";
    REQUIRE(WriteFileAtomic(oldDaily, "{}").ok);
    const auto oldTime = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 30);
    std::filesystem::last_write_time(oldDaily, oldTime);

    const std::size_t pruned = BackupManager::PruneOldDailyBackups(dataRoot / L"backups", 7);
    CHECK(pruned >= 1);
    CHECK_FALSE(std::filesystem::exists(oldDaily));
    CHECK(std::filesystem::exists(restored.rollbackSnapshotPath));
}

TEST_CASE("file logger supports concurrent UTF-8 writes and flush") {
    TempDirGuard dir("logs");
    const std::filesystem::path logsDir = dir.path / L"logs";
    std::filesystem::path logFile;

    {
        FileLogger logger(logsDir, 14);
        logFile = logger.CurrentLogFilePath();

        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&logger, t]() {
                for (int i = 0; i < 25; ++i) {
                    logger.Info("thread-" + std::to_string(t) + " msg-" + std::to_string(i) +
                                " \xE4\xB8\xAD\xE6\x96\x87");
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
        logger.Flush();
    }

    std::string bytes;
    std::string err;
    REQUIRE(ReadFileUtf8(logFile, bytes, err));
    int lines = 0;
    for (char ch : bytes) {
        if (ch == '\n') {
            ++lines;
        }
    }
    CHECK(lines == 100);
}

TEST_CASE("theme palette maps backgroundOpacity, cardOpacity, and readable contrast") {
    using namespace geekdesk::ui;

    CHECK(ParseHexColor("#2563EB").b == doctest::Approx(235.0f / 255.0f));
    CHECK(ParseHexColor("#FFF").r == doctest::Approx(1.0f));
    const ColorRgba fallback{0.1f, 0.2f, 0.3f, 0.4f};
    CHECK(ParseHexColor("not-a-color", fallback) == fallback);

    AppearanceSettings app;
    app.backdrop = BackdropMode::Acrylic;
    app.backgroundOpacity = 0.0;
    app.cardOpacity = 0.05;
    const ThemePalette low = BuildThemePalette(app, true, true);

    app.backgroundOpacity = 1.0;
    app.cardOpacity = 0.85;
    const ThemePalette high = BuildThemePalette(app, true, true);

    CHECK(low.useNativeBackdrop);
    CHECK(high.windowTint.a > low.windowTint.a + 0.5f);
    CHECK(high.contentCardBg.a > low.contentCardBg.a + 0.5f);
    CHECK(high.contentCardBg.r > high.windowTint.r + 0.05f);

    // Zero cardOpacity makes contentCardBg and contentCardBorder completely transparent
    app.cardOpacity = 0.0;
    const ThemePalette zeroCard = BuildThemePalette(app, true, true);
    CHECK(zeroCard.contentCardBg.a == doctest::Approx(0.0f));
    CHECK(zeroCard.contentCardBorder.a == doctest::Approx(0.0f));

    // Mica and MicaAlt produce distinct base tint colors
    app.backdrop = BackdropMode::Mica;
    const ThemePalette micaPal = BuildThemePalette(app, true, true);
    app.backdrop = BackdropMode::MicaAlt;
    const ThemePalette micaAltPal = BuildThemePalette(app, true, true);
    CHECK(micaPal.windowTint.b != doctest::Approx(micaAltPal.windowTint.b));

    // Fallback when DWM native backdrop is unavailable (e.g. Win10 / Gradient)
    app.backdrop = BackdropMode::Acrylic;
    app.cardOpacity = 0.85;
    const ThemePalette win10Fallback = BuildThemePalette(app, true, false);
    CHECK_FALSE(win10Fallback.useNativeBackdrop);
    CHECK(win10Fallback.windowTint.a == doctest::Approx(1.0f));

    // Dark theme forces readable white text even if migrated settings had "#000000"
    app.textColor = "#000000";
    const ThemePalette darkMigratedBlack = BuildThemePalette(app, true, true);
    CHECK(darkMigratedBlack.textPrimary.r > 0.9f);
    CHECK(darkMigratedBlack.textPrimary.g > 0.9f);
    CHECK(darkMigratedBlack.textPrimary.b > 0.9f);

    // Light theme keeps dark text when textColor is still stock white default
    app.textColor = "#FFFFFF";
    const ThemePalette lightDefault = BuildThemePalette(app, false, true);
    CHECK(lightDefault.textPrimary.r < 0.2f);

    app.textColor = "#FF5500";
    const ThemePalette lightCustom = BuildThemePalette(app, false, true);
    CHECK(lightCustom.textPrimary.r == doctest::Approx(1.0f));
}

TEST_CASE("icon cropper removes faint Shell outer rims separated by transparent moat") {
    using namespace geekdesk::ui;

    auto makeCanvas = [](int w, int h) {
        BgraImage img;
        img.width = w;
        img.height = h;
        img.pixels.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 0);
        return img;
    };
    auto setAlpha = [](BgraImage& img, int x, int y, std::uint8_t a) {
        const auto off = static_cast<std::size_t>((y * img.width + x) * 4);
        img.pixels[off + 0] = a;
        img.pixels[off + 1] = a;
        img.pixels[off + 2] = a;
        img.pixels[off + 3] = a;
    };

    // 1. 128x128 icon with faint 3px outer border + transparent moat at ringOffset=6 + 64x64 inner icon
    BgraImage rimmed = makeCanvas(128, 128);
    for (int i = 0; i < 128; ++i) {
        for (int b = 0; b < 3; ++b) {
            setAlpha(rimmed, i, b, 70);
            setAlpha(rimmed, i, 127 - b, 70);
            setAlpha(rimmed, b, i, 70);
            setAlpha(rimmed, 127 - b, i, 70);
        }
    }
    for (int y = 32; y < 96; ++y) {
        for (int x = 32; x < 96; ++x) {
            setAlpha(rimmed, x, y, 255);
        }
    }
    CHECK(HasTransparentMoat(rimmed, 6));
    const BgraImage croppedRim = TrimIconPadding(rimmed);
    CHECK(croppedRim.IsValid());
    CHECK(croppedRim.width <= 74);
    CHECK(croppedRim.height <= 74);
    CHECK(croppedRim.width >= 64);

    // 2. Full-bleed 128x128 artwork (120x120) must NOT be shrunk/cropped
    BgraImage fullBleed = makeCanvas(128, 128);
    for (int y = 4; y < 124; ++y) {
        for (int x = 4; x < 124; ++x) {
            setAlpha(fullBleed, x, y, 255);
        }
    }
    CHECK_FALSE(HasTransparentMoat(fullBleed, 6));
    const BgraImage keptFull = TrimIconPadding(fullBleed);
    CHECK(keptFull.width == 128);
    CHECK(keptFull.height == 128);
}

TEST_CASE("catalog mutator supports group/item CRUD, deduplication, reordering, and LinkedFolder guards") {
    CatalogDocument doc = CatalogDocument::CreateDefault();
    REQUIRE(doc.groups.size() == 1);

    const std::size_t g2 = AddManualGroup(doc, "DevTools");
    CHECK(g2 == 1);
    CHECK(RenameGroup(doc, g2, "Development"));
    CHECK(doc.groups[g2].name == "Development");
    CHECK_FALSE(RenameGroup(doc, g2, "   "));

    TempDirGuard linkedDir("mutator_linked");
    REQUIRE(WriteFileAtomic(linkedDir.path / L"SampleTool.exe", "bin").ok);
    const std::size_t g3 = AddLinkedFolderGroup(doc, "ToolsDir", utf8::PathToUtf8(linkedDir.path));
    CHECK(g3 == 2);
    CHECK(doc.groups[g3].kind == GroupKind::LinkedFolder);
    CHECK(doc.groups[g3].items.size() == 1);

    LaunchItem it1;
    it1.name = "AppA";
    it1.targetPath = "C:\\Apps\\A.exe";
    CHECK(AddItemToManualGroup(doc.groups[0], it1, true));
    // Case-insensitive duplicate rejected
    LaunchItem dup = it1;
    dup.targetPath = "c:\\apps\\a.exe";
    CHECK_FALSE(AddItemToManualGroup(doc.groups[0], dup, true));

    // Reject manual insertion/removal on LinkedFolder group
    CHECK_FALSE(AddItemToManualGroup(doc.groups[g3], it1, true));
    CHECK_FALSE(RemoveItemFromManualGroup(doc.groups[g3], 0));

    LaunchItem it2;
    it2.name = "AppB";
    it2.targetPath = "C:\\Apps\\B.exe";
    CHECK(AddItemToManualGroup(doc.groups[0], it2, true));
    CHECK(ReorderItem(doc.groups[0].items, 0, 1));
    CHECK(doc.groups[0].items[0].name == "AppB");

    CHECK(MoveItemBetweenManualGroups(doc, 0, 0, g2));
    CHECK(doc.groups[0].items.size() == 1);
    CHECK(doc.groups[g2].items.size() == 1);
    CHECK(doc.groups[g2].items[0].name == "AppB");

    // Reorder groups and verify last-group deletion restores fallback group
    CHECK(ReorderGroup(doc.groups, 2, 0));
    CHECK(doc.groups[0].name == "ToolsDir");
    CHECK(DeleteGroup(doc, 0));
    CHECK(DeleteGroup(doc, 0));
    CHECK(DeleteGroup(doc, 0));
    CHECK(doc.groups.size() == 1);
}

TEST_CASE("folder watcher detects real-time directory additions with debouncing and stops cleanly") {
    TempDirGuard watchDir("watcher");

    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::string> events;

    {
        geekdesk::platform::FolderWatcher watcher;
        watcher.Start({{"grp-watch", watchDir.path}},
                      [&](const std::string& groupId) {
                          std::lock_guard<std::mutex> lock(mu);
                          events.push_back(groupId);
                          cv.notify_all();
                      },
                      std::chrono::milliseconds(80));

        REQUIRE(WriteFileAtomic(watchDir.path / L"NewApp1.exe", "1").ok);
        REQUIRE(WriteFileAtomic(watchDir.path / L"NewApp2.exe", "2").ok);

        std::unique_lock<std::mutex> lock(mu);
        const bool notified = cv.wait_for(lock, std::chrono::seconds(3),
                                          [&]() { return !events.empty(); });
        REQUIRE(notified);
        CHECK(events[0] == "grp-watch");
        // Debounce window should coalesce both rapid writes cleanly
        CHECK(events.size() <= 2);
    }
}

TEST_CASE("backup recovery cascades past a corrupted newest snapshot to an older valid daily backup") {
    TempDirGuard dir("cascade_recovery");
    const std::filesystem::path dataRoot = dir.path / L"data";
    std::string err;
    REQUIRE(BackupManager::EnsureDataLayout(dataRoot, err));

    AppSettings sValid = AppSettings::CreateDefault();
    sValid.window.width = 960.0;
    CatalogDocument cValid = CatalogDocument::CreateDefault();
    cValid.groups[0].name = "RecoveredGroup";

    // Older valid daily backups
    REQUIRE(WriteFileAtomic(dataRoot / L"backups" / L"settings-2026-11-18.json",
                            SerializeSettings(sValid))
                .ok);
    REQUIRE(WriteFileAtomic(dataRoot / L"backups" / L"catalog-2026-11-18.json",
                            SerializeCatalog(cValid))
                .ok);

    // Newer corrupted daily backups + corrupted primary files
    REQUIRE(WriteFileAtomic(dataRoot / L"backups" / L"settings-2026-11-19.json",
                            "{ corrupted daily settings")
                .ok);
    REQUIRE(WriteFileAtomic(dataRoot / L"backups" / L"catalog-2026-11-19.json",
                            "{\"schemaVersion\": 999}")
                .ok);
    REQUIRE(WriteFileAtomic(dataRoot / L"settings.json", "invalid json").ok);
    REQUIRE(WriteFileAtomic(dataRoot / L"catalog.json", "invalid json").ok);

    const auto sRec = BackupManager::LoadSettingsWithRecovery(dataRoot);
    REQUIRE(sRec.ok);
    CHECK(sRec.recoveredFromBackup);
    CHECK(sRec.value.window.width == doctest::Approx(960.0));
    CHECK(std::filesystem::exists(sRec.quarantinedCorruptPath));

    const auto cRec = BackupManager::LoadCatalogWithRecovery(dataRoot);
    REQUIRE(cRec.ok);
    CHECK(cRec.recoveredFromBackup);
    REQUIRE(cRec.value.groups.size() == 1);
    CHECK(cRec.value.groups[0].name == "RecoveredGroup");
    CHECK(std::filesystem::exists(cRec.quarantinedCorruptPath));
}

TEST_CASE("folder watcher survives rapid Start/Stop restarts without deadlock") {
    TempDirGuard watchDir("watcher_restart");
    geekdesk::platform::FolderWatcher watcher;

    std::atomic<int> hits{0};
    for (int i = 0; i < 10; ++i) {
        watcher.Start({{"g-rapid", watchDir.path}},
                      [&](const std::string&) { hits.fetch_add(1, std::memory_order_relaxed); },
                      std::chrono::milliseconds(40));
        if (i == 9) {
            REQUIRE(WriteFileAtomic(watchDir.path / L"final.txt", "ok").ok);
            for (int waitMs = 0; waitMs < 2000 && hits.load() == 0; waitMs += 20) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
    }
    watcher.Stop();
    CHECK(hits.load() >= 1);
}

TEST_CASE("windows path normalization strips quotes, trims, expands env vars, and normalizes slashes") {
    const std::filesystem::path emptyNorm =
        geekdesk::core::utf8::NormalizeWindowsPathInput(L"   \"\"  ");
    CHECK(emptyNorm.empty());

    const std::filesystem::path quotedNorm =
        geekdesk::core::utf8::NormalizeWindowsPathInput(L"  \"C:/Windows/System32/notepad.exe\"  ");
    CHECK(quotedNorm.wstring() == L"C:\\Windows\\System32\\notepad.exe");

    const std::filesystem::path envNorm =
        geekdesk::core::utf8::NormalizeWindowsPathInput(L"\"%SystemRoot%/notepad.exe\"");
    CHECK(envNorm.wstring().find(L"%SystemRoot%") == std::wstring::npos);
    CHECK(envNorm.filename().wstring() == L"notepad.exe");
}

TEST_CASE("desktop archive policy validates paths, desktop children, OneDrive, and sanitization") {
    using namespace geekdesk::core;

    CHECK(IsPathEqualOrUnder(L"D:/Archive/Work/doc.docx", L"d:\\archive\\"));
    CHECK(IsPathEqualOrUnder(L"D:\\Archive", L"d:\\archive\\"));
    CHECK_FALSE(IsPathEqualOrUnder(L"C:\\Users\\a\\Desktop2\\file.txt", L"C:\\Users\\a\\Desktop"));

    const DesktopKnownFolders desktops{L"C:\\Users\\miku\\OneDrive\\Desktop",
                                       L"C:\\Users\\Public\\Desktop"};
    CHECK(IsDirectChildOfDesktop(L"C:/Users/MIKU/onedrive/desktop/test.lnk", desktops));
    CHECK(IsDirectChildOfDesktop(L"C:\\Users\\Public\\Desktop\\QQ.lnk", desktops));
    CHECK_FALSE(IsDirectChildOfDesktop(L"C:\\Users\\miku\\OneDrive\\Desktop\\Sub\\inner.txt",
                                       desktops));
    CHECK_FALSE(IsDirectChildOfDesktop(L"D:\\Projects\\app.exe", desktops));

    const std::filesystem::path dataDir(L"D:\\Tools\\GeekDeskCpp\\data");
    CHECK(ValidateArchiveDirectory(L"", desktops, dataDir) == ArchiveDirValidation::Empty);
    CHECK(ValidateArchiveDirectory(L"C:\\Users\\miku\\OneDrive\\Desktop", desktops, dataDir) ==
          ArchiveDirValidation::InsideDesktop);
    CHECK(ValidateArchiveDirectory(L"C:\\Users\\miku\\OneDrive\\Desktop\\Archive", desktops,
                                   dataDir) == ArchiveDirValidation::InsideDesktop);
    CHECK(ValidateArchiveDirectory(L"C:\\Users\\miku\\OneDrive", desktops, dataDir) ==
          ArchiveDirValidation::InsideDesktop);
    CHECK(ValidateArchiveDirectory(L"D:\\Tools\\GeekDeskCpp\\data\\archive", desktops, dataDir) ==
          ArchiveDirValidation::InsideAppData);
    CHECK(ValidateArchiveDirectory(L"D:\\DesktopArchive", desktops, dataDir) ==
          ArchiveDirValidation::Ok);

    CHECK(WouldLeaveOneDrive(desktops.userDesktop, L"D:\\DesktopArchive"));
    CHECK_FALSE(WouldLeaveOneDrive(desktops.userDesktop,
                                   L"C:\\Users\\miku\\OneDrive\\GeekDeskArchive"));
    CHECK_FALSE(WouldLeaveOneDrive(L"C:\\Users\\miku\\Desktop", L"D:\\DesktopArchive"));

    CHECK(SanitizeGroupFolderName("\xE5\x8A\x9E\xE5\x85\xAC") == L"\x529E\x516C");
    CHECK(SanitizeGroupFolderName("A/B:C*D?E.") == L"A_B_C_D_E");
    CHECK(SanitizeGroupFolderName("   ... ") == L"Default");
    CHECK(SanitizeGroupFolderName("con") == L"_con");

    LaunchItem archivedLnk;
    archivedLnk.targetPath = "C:\\Program Files\\Tencent\\QQNT\\QQ.exe";
    archivedLnk.lnkPath = "D:\\DesktopArchive\\Social\\QQ.lnk";
    const auto foundLnk = FindArchivedPhysicalPath(archivedLnk, L"D:\\DesktopArchive");
    REQUIRE(foundLnk.has_value());
    CHECK(foundLnk->wstring() == L"D:\\DesktopArchive\\Social\\QQ.lnk");

    LaunchItem archivedFile;
    archivedFile.targetPath = "D:\\DesktopArchive\\Work\\report.xlsx";
    const auto foundFile = FindArchivedPhysicalPath(archivedFile, L"D:\\DesktopArchive");
    REQUIRE(foundFile.has_value());
    CHECK(foundFile->wstring() == L"D:\\DesktopArchive\\Work\\report.xlsx");

    LaunchItem nonArchived;
    nonArchived.targetPath = "C:\\Program Files\\App\\app.exe";
    CHECK_FALSE(FindArchivedPhysicalPath(nonArchived, L"D:\\DesktopArchive").has_value());
}

TEST_CASE("settings JSON round-trips optional desktopArchiveDir cleanly") {
    geekdesk::core::AppSettings s = geekdesk::core::AppSettings::CreateDefault();
    s.behavior.desktopArchiveDir = "D:\\MyDesktopArchive";
    const std::string json = geekdesk::storage::SerializeSettings(s);
    const auto parsed = geekdesk::storage::DeserializeSettings(json);
    REQUIRE(parsed.ok);
    REQUIRE(parsed.value.behavior.desktopArchiveDir.has_value());
    CHECK(*parsed.value.behavior.desktopArchiveDir == "D:\\MyDesktopArchive");

    geekdesk::core::AppSettings sDefault = geekdesk::core::AppSettings::CreateDefault();
    const std::string jsonDefault = geekdesk::storage::SerializeSettings(sDefault);
    const auto parsedDefault = geekdesk::storage::DeserializeSettings(jsonDefault);
    REQUIRE(parsedDefault.ok);
    CHECK_FALSE(parsedDefault.value.behavior.desktopArchiveDir.has_value());
}

TEST_CASE("file identity tracks same-volume renames, rejects deleted files and recycle bin, and respects custom nicknames") {
    using namespace geekdesk::core;

    CHECK(IsPathInRecycleBin(L"W:\\$Recycle.Bin\\S-1-5-21-123\\$RABC.txt"));
    CHECK(IsPathInRecycleBin(L"C:/$RECYCLE.BIN/S-1-5-21/test.exe"));
    CHECK_FALSE(IsPathInRecycleBin(L"W:\\Work\\doc.txt"));

    CHECK(ShouldAutoUpdateDisplayName("\xE6\x96\xB0\xE5\xBB\xBA\xE6\x96\x87\xE6\x9C\xAC\xE6\x96\x87\xE6\xA1\xA3.txt",
                                      L"D:\\Notes\\\x65B0\x5EFA\x6587\x672C\x6587\x6863.txt"));
    CHECK(ShouldAutoUpdateDisplayName("QQ", L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe"));
    CHECK_FALSE(ShouldAutoUpdateDisplayName("\xE6\x88\x91\xE7\x9A\x84\xE8\x84\x9A\xE6\x9C\xAC",
                                            L"D:\\Notes\\old.txt"));

    CHECK(DeriveDisplayNameFromPath(L"D:\\Scripts\\\x9CB8\x4E91\x6269\x5C55\x811A\x672C.txt",
                                    ItemKind::File) ==
          "\xE9\xB2\xB8\xE4\xBA\x91\xE6\x89\xA9\xE5\xB1\x95\xE8\x84\x9A\xE6\x9C\xAC.txt");
    CHECK(DeriveDisplayNameFromPath(L"C:\\Tools\\MyApp.exe", ItemKind::File) == "MyApp");

    TempDirGuard dir("file_id_recovery");
    const std::filesystem::path oldFile = dir.path / L"old_doc.txt";
    const std::filesystem::path renamedFile = dir.path / L"renamed_doc.txt";
    REQUIRE(geekdesk::storage::WriteFileAtomic(oldFile, "hello").ok);

    const auto captured = CaptureFileIdentity(oldFile);
    REQUIRE(captured.has_value());

    std::error_code ec;
    std::filesystem::rename(oldFile, renamedFile, ec);
    REQUIRE_FALSE(ec);

    const FileIdRecoveryResult recovered = TryRecoverPathByFileId(*captured, oldFile);
    CHECK(recovered.status == FileIdRecoveryStatus::Recovered);
    CHECK(recovered.recoveredPath.filename().wstring() == L"renamed_doc.txt");

    std::filesystem::remove(renamedFile, ec);
    REQUIRE_FALSE(ec);
    const FileIdRecoveryResult deletedRes = TryRecoverPathByFileId(*captured, oldFile);
    CHECK(deletedRes.status == FileIdRecoveryStatus::NotFound);

    CatalogDocument cat = CatalogDocument::CreateDefault();
    LaunchItem item;
    item.id = "item-1";
    item.name = "old_doc.txt";
    item.kind = ItemKind::File;
    item.targetPath = utf8::PathToUtf8(oldFile);
    item.fileId = captured;
    cat.groups[0].items.push_back(item);

    const std::string catJson = geekdesk::storage::SerializeCatalog(cat);
    const auto parsedCat = geekdesk::storage::DeserializeCatalog(catJson);
    REQUIRE(parsedCat.ok);
    REQUIRE(parsedCat.value.groups.size() == 1);
    REQUIRE(parsedCat.value.groups[0].items.size() == 1);
    REQUIRE(parsedCat.value.groups[0].items[0].fileId.has_value());
    CHECK(*parsedCat.value.groups[0].items[0].fileId == *captured);
}

TEST_CASE("linked folder entry name validation, rename seed, and move safety") {
    CHECK(ValidateWindowsEntryName("\xE5\xB9\xB2\xE9\x83\xA8\xE5\xAD\xA6\xE9\x99\xA2") ==
          EntryNameValidation::Ok);
    CHECK(ValidateWindowsEntryName("Invoice-27337722.pdf") == EntryNameValidation::Ok);
    CHECK(ValidateWindowsEntryName("   ") == EntryNameValidation::Empty);
    CHECK(ValidateWindowsEntryName(".") == EntryNameValidation::DotOrDotDot);
    CHECK(ValidateWindowsEntryName("..") == EntryNameValidation::DotOrDotDot);
    CHECK(ValidateWindowsEntryName("report.") == EntryNameValidation::TrailingDotOrSpace);
    CHECK(ValidateWindowsEntryName("a/b") == EntryNameValidation::InvalidChars);
    CHECK(ValidateWindowsEntryName("bad*name") == EntryNameValidation::InvalidChars);
    CHECK(ValidateWindowsEntryName("CON") == EntryNameValidation::ReservedDeviceName);
    CHECK(ValidateWindowsEntryName("nul.txt") == EntryNameValidation::ReservedDeviceName);

    const auto pdfSeed = BuildRenameDialogSeed(L"W:\\Desktop\\Invoice-27337722.pdf", false);
    CHECK(pdfSeed.initialUtf8 == "Invoice-27337722.pdf");
    CHECK(pdfSeed.selectEndUtf16 == 16);
    CHECK(pdfSeed.preservedExtension.empty());

    const auto lnkSeed = BuildRenameDialogSeed(L"W:\\Desktop\\WeChat.lnk", false);
    CHECK(lnkSeed.initialUtf8 == "WeChat");
    CHECK(lnkSeed.selectEndUtf16 == -1);
    CHECK(lnkSeed.preservedExtension == ".lnk");

    const auto dirSeed = BuildRenameDialogSeed(L"W:\\Desktop\\\x5E72\x90E8\x5B66\x9662", true);
    CHECK(dirSeed.initialUtf8 == "\xE5\xB9\xB2\xE9\x83\xA8\xE5\xAD\xA6\xE9\x99\xA2");
    CHECK(dirSeed.selectEndUtf16 == -1);

    const auto resLnk = ResolveRenamedEntryFileName(L"W:\\Desktop\\WeChat.lnk", false, "Weixin");
    CHECK(resLnk.validation == EntryNameValidation::Ok);
    CHECK(resLnk.finalFileNameUtf8 == "Weixin.lnk");
    CHECK_FALSE(resLnk.sameName);

    const auto resCase = ResolveRenamedEntryFileName(L"W:\\Desktop\\ai", true, "AI");
    CHECK(resCase.validation == EntryNameValidation::Ok);
    CHECK(resCase.finalFileNameUtf8 == "AI");
    CHECK(resCase.caseOnlyChange);
    CHECK_FALSE(resCase.sameName);

    const auto resSame = ResolveRenamedEntryFileName(L"W:\\Desktop\\AI", true, "AI");
    CHECK(resSame.validation == EntryNameValidation::Ok);
    CHECK(resSame.sameName);

    CHECK(CanMoveIntoFolder(L"W:\\Desktop\\Invoice.pdf", L"W:\\Desktop\\Other"));
    CHECK(CanMoveIntoFolder(L"W:\\Desktop\\SubA", L"W:\\Desktop\\SubB"));
    CHECK_FALSE(CanMoveIntoFolder(L"W:\\Desktop\\SubA", L"W:\\Desktop\\SubA"));
    CHECK_FALSE(CanMoveIntoFolder(L"W:\\Desktop\\SubA", L"W:\\Desktop\\SubA\\Nested"));
    CHECK_FALSE(CanMoveIntoFolder(L"W:\\Desktop\\SubA\\Invoice.pdf", L"W:\\Desktop\\SubA"));

    TempDirGuard dir("suggest_folder");
    const std::string first = SuggestNewFolderName(dir.path, "New Folder");
    CHECK(first == "New Folder");
    std::filesystem::create_directories(dir.path / utf8::PathFromUtf8(first));
    const std::string second = SuggestNewFolderName(dir.path, "New Folder");
    CHECK(second == "New Folder (2)");
    std::filesystem::create_directories(dir.path / utf8::PathFromUtf8(second));
    CHECK(SuggestNewFolderName(dir.path, "New Folder") == "New Folder (3)");
}

TEST_CASE("manual group physical entry resolution, rename policy, and folder drop zones") {
    TempDirGuard dir("manual_ops");
    const std::filesystem::path archiveRoot = dir.path / L"Archive";
    const std::filesystem::path subDir = archiveRoot / L"Docs";
    const std::filesystem::path lnkFile = dir.path / L"WeChat.lnk";
    const std::filesystem::path realExe = dir.path / L"WeChat.exe";
    const std::filesystem::path pdfFile = dir.path / L"Invoice.pdf";
    const std::filesystem::path archivedExe = subDir / L"Tool.exe";
    std::filesystem::create_directories(subDir);
    REQUIRE(geekdesk::storage::WriteFileAtomic(lnkFile, "lnk").ok);
    REQUIRE(geekdesk::storage::WriteFileAtomic(realExe, "exe").ok);
    REQUIRE(geekdesk::storage::WriteFileAtomic(pdfFile, "pdf").ok);
    REQUIRE(geekdesk::storage::WriteFileAtomic(archivedExe, "exe").ok);

    LaunchItem lnkItem;
    lnkItem.id = "1";
    lnkItem.name = "WeChat";
    lnkItem.kind = ItemKind::File;
    lnkItem.targetPath = utf8::PathToUtf8(realExe);
    lnkItem.lnkPath = utf8::PathToUtf8(lnkFile);
    const auto physLnk = ResolvePhysicalDiskEntry(lnkItem);
    REQUIRE(physLnk.has_value());
    CHECK(physLnk->isFromLnkPath);
    CHECK_FALSE(physLnk->isDirectory);
    CHECK(physLnk->path.filename().wstring() == L"WeChat.lnk");
    CHECK(ShouldRenameOnDiskInManualGroup(*physLnk, archiveRoot));

    LaunchItem exeItem;
    exeItem.id = "2";
    exeItem.name = "WeChat";
    exeItem.kind = ItemKind::File;
    exeItem.targetPath = utf8::PathToUtf8(realExe);
    const auto physExe = ResolvePhysicalDiskEntry(exeItem);
    REQUIRE(physExe.has_value());
    CHECK_FALSE(physExe->isFromLnkPath);
    CHECK_FALSE(ShouldRenameOnDiskInManualGroup(*physExe, archiveRoot));

    LaunchItem archExeItem;
    archExeItem.id = "3";
    archExeItem.name = "Tool";
    archExeItem.kind = ItemKind::File;
    archExeItem.targetPath = utf8::PathToUtf8(archivedExe);
    const auto physArchExe = ResolvePhysicalDiskEntry(archExeItem);
    REQUIRE(physArchExe.has_value());
    CHECK(ShouldRenameOnDiskInManualGroup(*physArchExe, archiveRoot));

    LaunchItem pdfItem;
    pdfItem.id = "4";
    pdfItem.name = "Invoice.pdf";
    pdfItem.kind = ItemKind::File;
    pdfItem.targetPath = utf8::PathToUtf8(pdfFile);
    const auto physPdf = ResolvePhysicalDiskEntry(pdfItem);
    REQUIRE(physPdf.has_value());
    CHECK(ShouldRenameOnDiskInManualGroup(*physPdf, archiveRoot));

    LaunchItem dirItem;
    dirItem.id = "5";
    dirItem.name = "Docs";
    dirItem.kind = ItemKind::Folder;
    dirItem.targetPath = utf8::PathToUtf8(subDir);
    const auto physDir = ResolvePhysicalDiskEntry(dirItem);
    REQUIRE(physDir.has_value());
    CHECK(physDir->isDirectory);
    CHECK(ShouldRenameOnDiskInManualGroup(*physDir, std::nullopt));

    LaunchItem urlItem;
    urlItem.id = "6";
    urlItem.name = "Example";
    urlItem.kind = ItemKind::Url;
    urlItem.targetPath = "https://example.com";
    CHECK_FALSE(ResolvePhysicalDiskEntry(urlItem).has_value());

    CHECK(ClassifyFolderTileDropZone(10.0f, 0.0f, 100.0f) == TileDropZone::ReorderBefore);
    CHECK(ClassifyFolderTileDropZone(21.9f, 0.0f, 100.0f) == TileDropZone::ReorderBefore);
    CHECK(ClassifyFolderTileDropZone(23.0f, 0.0f, 100.0f) == TileDropZone::MoveIntoFolder);
    CHECK(ClassifyFolderTileDropZone(50.0f, 0.0f, 100.0f) == TileDropZone::MoveIntoFolder);
    CHECK(ClassifyFolderTileDropZone(77.0f, 0.0f, 100.0f) == TileDropZone::MoveIntoFolder);
    CHECK(ClassifyFolderTileDropZone(78.1f, 0.0f, 100.0f) == TileDropZone::ReorderAfter);
    CHECK(ClassifyFolderTileDropZone(95.0f, 0.0f, 100.0f) == TileDropZone::ReorderAfter);
}

TEST_CASE("deduplication respects arguments and workingDirectory and supports large groups") {
    CatalogDocument doc = CatalogDocument::CreateDefault();
    REQUIRE(doc.groups.size() == 1);
    CategoryGroup& grp = doc.groups[0];

    LaunchItem pwa1;
    pwa1.name = "PWA One";
    pwa1.targetPath = "C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe";
    pwa1.arguments = "--profile-directory=Default --app-id=aaa";
    CHECK(AddItemToManualGroup(grp, pwa1, true));

    LaunchItem pwa2;
    pwa2.name = "PWA Two";
    pwa2.targetPath = "C:\\Program Files\\Google\\Chrome\\Application\\chrome_proxy.exe";
    pwa2.arguments = "--profile-directory=Default --app-id=bbb";
    CHECK(AddItemToManualGroup(grp, pwa2, true));

    LaunchItem pwa1Dup;
    pwa1Dup.name = "PWA One Dup";
    pwa1Dup.targetPath = "c:\\program files\\google\\chrome\\application\\chrome_proxy.exe";
    pwa1Dup.arguments = "--PROFILE-DIRECTORY=default --APP-ID=AAA";
    CHECK_FALSE(AddItemToManualGroup(grp, pwa1Dup, true));

    LaunchItem cmdA;
    cmdA.name = "Cmd ProjA";
    cmdA.targetPath = "C:\\Windows\\System32\\cmd.exe";
    cmdA.workingDirectory = "D:\\ProjA";
    CHECK(AddItemToManualGroup(grp, cmdA, true));

    LaunchItem cmdB;
    cmdB.name = "Cmd ProjB";
    cmdB.targetPath = "C:\\Windows\\System32\\cmd.exe";
    cmdB.workingDirectory = "D:\\ProjB";
    CHECK(AddItemToManualGroup(grp, cmdB, true));

    LaunchItem foo1;
    foo1.name = "Foo";
    foo1.targetPath = "C:\\Apps\\Foo.exe";
    CHECK(AddItemToManualGroup(grp, foo1, true));

    LaunchItem foo2;
    foo2.name = "Foo With WD";
    foo2.targetPath = "C:\\Apps\\Foo.exe";
    foo2.workingDirectory = "C:\\Apps";
    CHECK_FALSE(AddItemToManualGroup(grp, foo2, true));

    CatalogDocument largeDoc = CatalogDocument::CreateDefault();
    REQUIRE(largeDoc.groups.size() == 1);
    for (int i = 0; i < 150; ++i) {
        char nameBuf[32]{};
        char pathBuf[64]{};
        std::snprintf(nameBuf, sizeof(nameBuf), "Item_%03d", i);
        std::snprintf(pathBuf, sizeof(pathBuf), "C:\\Apps\\Item_%03d.exe", i);
        LaunchItem it;
        it.name = nameBuf;
        it.targetPath = pathBuf;
        CHECK(AddItemToManualGroup(largeDoc.groups[0], std::move(it), true));
    }
    CHECK(largeDoc.groups[0].items.size() == 150);

    const std::string json = SerializeCatalog(largeDoc);
    const auto parsed = DeserializeCatalog(json);
    CHECK(parsed.ok);
    REQUIRE(parsed.value.groups.size() == 1);
    CHECK(parsed.value.groups[0].items.size() == 150);

    SearchEngine engine;
    engine.Rebuild(parsed.value);
    const auto matches = engine.Search("Item_", 256);
    CHECK(matches.size() == 150);
}

TEST_CASE("shell virtual items parse from CIDA, add to manual group, serialize, and search") {
    CHECK(utf8::IsShellVirtualPath("::{645FF040-5081-101B-9F08-00AA002F954E}"));
    CHECK(utf8::IsShellVirtualPath("  ::{20D04FE0-3AEA-1069-A2D8-08002B30309D}  "));
    CHECK(utf8::IsShellVirtualPath("shell:RecycleBinFolder"));
    CHECK(utf8::IsShellVirtualPath("SHELL:AppsFolder\\App"));
    CHECK_FALSE(utf8::IsShellVirtualPath(""));
    CHECK_FALSE(utf8::IsShellVirtualPath("C:\\Windows\\notepad.exe"));
    CHECK_FALSE(utf8::IsShellVirtualPath("https://example.com"));
    CHECK_FALSE(utf8::IsShellVirtualPath("\\\\server\\share"));

    // Malformed / truncated CIDA buffers must return empty safely
    CHECK(geekdesk::ui::ExternalDropTarget::ExtractEntriesFromCida(nullptr, 0).empty());
    const std::uint8_t tiny[4]{1, 0, 0, 0};
    CHECK(geekdesk::ui::ExternalDropTarget::ExtractEntriesFromCida(tiny, sizeof(tiny)).empty());

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needCoUninit = SUCCEEDED(coHr);
    struct CoGuard {
        bool uninit;
        ~CoGuard() {
            if (uninit) {
                CoUninitialize();
            }
        }
    } coGuard{needCoUninit};

    PIDLIST_ABSOLUTE recyclePidl = nullptr;
    PIDLIST_ABSOLUTE thisPcPidl = nullptr;
    const HRESULT hr1 = SHParseDisplayName(L"::{645FF040-5081-101B-9F08-00AA002F954E}", nullptr,
                                           &recyclePidl, 0, nullptr);
    const HRESULT hr2 = SHParseDisplayName(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", nullptr,
                                           &thisPcPidl, 0, nullptr);
    struct PidlListGuard {
        PIDLIST_ABSOLUTE p1;
        PIDLIST_ABSOLUTE p2;
        ~PidlListGuard() {
            if (p1 != nullptr) {
                CoTaskMemFree(p1);
            }
            if (p2 != nullptr) {
                CoTaskMemFree(p2);
            }
        }
    } pidlGuard{recyclePidl, thisPcPidl};

    REQUIRE(SUCCEEDED(hr1));
    REQUIRE(recyclePidl != nullptr);
    REQUIRE(SUCCEEDED(hr2));
    REQUIRE(thisPcPidl != nullptr);

    const UINT sz1 = ILGetSize(recyclePidl);
    const UINT sz2 = ILGetSize(thisPcPidl);
    const UINT emptyDesktopPidl = 0; // 2-byte zero terminator
    const std::size_t headerSize = sizeof(UINT) * 4;
    const std::size_t offParent = headerSize;
    const std::size_t offChild1 = offParent + sizeof(std::uint16_t);
    const std::size_t offChild2 = offChild1 + sz1;
    std::vector<std::uint8_t> cidaBuf(offChild2 + sz2, 0);

    const UINT cidl = 2;
    const UINT o0 = static_cast<UINT>(offParent);
    const UINT o1 = static_cast<UINT>(offChild1);
    const UINT o2 = static_cast<UINT>(offChild2);
    std::memcpy(cidaBuf.data() + 0, &cidl, sizeof(UINT));
    std::memcpy(cidaBuf.data() + sizeof(UINT) * 1, &o0, sizeof(UINT));
    std::memcpy(cidaBuf.data() + sizeof(UINT) * 2, &o1, sizeof(UINT));
    std::memcpy(cidaBuf.data() + sizeof(UINT) * 3, &o2, sizeof(UINT));
    std::memcpy(cidaBuf.data() + offParent, &emptyDesktopPidl, sizeof(std::uint16_t));
    std::memcpy(cidaBuf.data() + offChild1, recyclePidl, sz1);
    std::memcpy(cidaBuf.data() + offChild2, thisPcPidl, sz2);

    const auto entries =
        geekdesk::ui::ExternalDropTarget::ExtractEntriesFromCida(cidaBuf.data(), cidaBuf.size());
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].isVirtualShellItem);
    CHECK(entries[1].isVirtualShellItem);
    CHECK_FALSE(entries[0].displayName.empty());
    CHECK_FALSE(entries[1].displayName.empty());
    CHECK(utf8::ToLowerAscii(entries[0].parsingPath) ==
          "::{645ff040-5081-101b-9f08-00aa002f954e}");
    CHECK(utf8::ToLowerAscii(entries[1].parsingPath) ==
          "::{20d04fe0-3aea-1069-a2d8-08002b30309d}");

    CatalogDocument doc = CatalogDocument::CreateDefault();
    REQUIRE(doc.groups.size() == 1);
    for (const auto& entry : entries) {
        LaunchItem it;
        it.kind = ItemKind::SystemItem;
        it.name = entry.displayName;
        it.targetPath = entry.parsingPath;
        CHECK(AddItemToManualGroup(doc.groups[0], std::move(it), true));
    }
    LaunchItem dupRecycle;
    dupRecycle.kind = ItemKind::SystemItem;
    dupRecycle.name = "Recycle Dup";
    dupRecycle.targetPath = "::{645FF040-5081-101B-9F08-00AA002F954E}";
    CHECK_FALSE(AddItemToManualGroup(doc.groups[0], dupRecycle, true));

    CHECK_FALSE(ResolvePhysicalDiskEntry(doc.groups[0].items[0]).has_value());

    const std::string json = SerializeCatalog(doc);
    const auto parsed = DeserializeCatalog(json);
    CHECK(parsed.ok);
    REQUIRE(parsed.value.groups.size() == 1);
    REQUIRE(parsed.value.groups[0].items.size() == 2);
    CHECK(parsed.value.groups[0].items[0].kind == ItemKind::SystemItem);
    CHECK(parsed.value.groups[0].items[1].kind == ItemKind::SystemItem);

    SearchEngine engine;
    engine.Rebuild(parsed.value);
    const auto found = engine.Search(entries[0].displayName, 10);
    CHECK_FALSE(found.empty());
}

TEST_CASE("HidePolicy OnDeactivateOrLaunch helpers and autoStartSilent JSON round-trip") {
    using namespace geekdesk::core;
    using namespace geekdesk::storage;

    CHECK(ToString(HidePolicy::OnDeactivateOrLaunch) == "OnDeactivateOrLaunch");
    REQUIRE(ParseHidePolicy("OnDeactivateOrLaunch").has_value());
    CHECK(*ParseHidePolicy("OnDeactivateOrLaunch") == HidePolicy::OnDeactivateOrLaunch);
    REQUIRE(ParseHidePolicy("ondeactivateorlaunch").has_value());
    CHECK(*ParseHidePolicy("ondeactivateorlaunch") == HidePolicy::OnDeactivateOrLaunch);

    CHECK(ShouldHideOnDeactivate(HidePolicy::OnDeactivate));
    CHECK_FALSE(ShouldHideAfterLaunch(HidePolicy::OnDeactivate));

    CHECK_FALSE(ShouldHideOnDeactivate(HidePolicy::AfterLaunch));
    CHECK(ShouldHideAfterLaunch(HidePolicy::AfterLaunch));

    CHECK_FALSE(ShouldHideOnDeactivate(HidePolicy::ManualOnly));
    CHECK_FALSE(ShouldHideAfterLaunch(HidePolicy::ManualOnly));

    CHECK(ShouldHideOnDeactivate(HidePolicy::OnDeactivateOrLaunch));
    CHECK(ShouldHideAfterLaunch(HidePolicy::OnDeactivateOrLaunch));

    CHECK_FALSE(ShouldHideOnDeactivate(HidePolicy::OnDeactivate, true));
    CHECK_FALSE(ShouldHideOnDeactivate(HidePolicy::AfterLaunch, true));
    CHECK_FALSE(ShouldHideOnDeactivate(HidePolicy::ManualOnly, true));
    CHECK_FALSE(ShouldHideOnDeactivate(HidePolicy::OnDeactivateOrLaunch, true));

    AppSettings s = AppSettings::CreateDefault();
    CHECK_FALSE(s.behavior.autoStartSilent);
    s.window.hidePolicy = HidePolicy::OnDeactivateOrLaunch;
    s.behavior.autoStart = true;
    s.behavior.autoStartSilent = true;

    const std::string json = SerializeSettings(s);
    const auto parsed = DeserializeSettings(json);
    REQUIRE(parsed.ok);
    CHECK(parsed.value.window.hidePolicy == HidePolicy::OnDeactivateOrLaunch);
    CHECK(parsed.value.behavior.autoStart);
    CHECK(parsed.value.behavior.autoStartSilent);

    const std::string legacyJson = R"({"schemaVersion":1,"behavior":{"autoStart":true}})";
    const auto legacyParsed = DeserializeSettings(legacyJson);
    REQUIRE(legacyParsed.ok);
    CHECK(legacyParsed.value.behavior.autoStart);
    CHECK_FALSE(legacyParsed.value.behavior.autoStartSilent);
}
