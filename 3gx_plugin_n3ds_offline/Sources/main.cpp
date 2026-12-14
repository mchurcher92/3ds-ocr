#include <3ds.h>
#include <CTRPluginFramework.hpp>
#include <atomic>
#include <cstring>

#include "csvc.h"
#include "ocr_client.hpp"
#include "payload_abi.hpp"

extern "C" bool HbBootLogIsEnabled(void);
extern "C" const void * const * Host_GetKeepTable(void);

namespace CTRPluginFramework
{
    __attribute__((section(".bss.payload_arena"), aligned(4096), used))
    static uint8_t s_payloadArena[OcrPayload::kPayloadArenaSize];

    static const OcrPayload::PayloadApi *s_api = nullptr;
    static std::atomic<bool> s_payloadActive{false};
    static std::string s_lastLoadError;

    void PatchProcess(FwkSettings &settings)
    {
        settings.CloseMenuWithB = true;
        settings.AllowActionReplay = false;
        settings.AllowSearchEngine = false;
        settings.WaitTimeToBoot = Seconds(5.f);
        settings.UseGameHidMemory = true;
    }

    static MenuEntry *s_entryAnkiLogin = nullptr;
    static MenuEntry *s_entryAnkiMode = nullptr;
    static MenuEntry *s_entryAnkiConnect = nullptr;
    static MenuEntry *s_entryAnkiSync = nullptr;
    static MenuEntry *s_entryOfflineMode = nullptr;
    static MenuEntry *s_entryHotReload = nullptr;
    static MenuEntry *s_entryLookupStyle = nullptr;

    static MenuEntry *s_entryActivation = nullptr;
    static MenuEntry *s_entryLookup = nullptr;
    static MenuEntry *s_entryModeToggle = nullptr;
    static MenuEntry *s_entrySwitchScreen = nullptr;
    static MenuEntry *s_entryAddAnki = nullptr;
    static MenuEntry *s_entryPrevEntry = nullptr;
    static MenuEntry *s_entryNextEntry = nullptr;
    static MenuEntry *s_entryPrevOcr = nullptr;
    static MenuEntry *s_entryNextOcr = nullptr;
    static MenuEntry *s_entryExitSession = nullptr;

    static void UpdateOfflineModeEntryName(void)
    {
        if (!s_entryOfflineMode) return;
        if (!s_api) {
            s_entryOfflineMode->Name() = "OCR Mode: [Payload Not Loaded]";
            return;
        }
        if (!s_api->IsNew3DS()) {
            s_entryOfflineMode->Name() = "OCR Mode: [Online Only (Old 3DS)]";
        } else {
            s_entryOfflineMode->Name() = s_api->IsOfflineModeEnabled()
                ? "OCR Mode: [Offline (N3DS On-Board)]"
                : "OCR Mode: [Online (PC Server)]";
        }
    }

    static void UpdateAnkiEntryName(void)
    {
        if (!s_api) return;
        if (s_entryAnkiLogin)
            s_entryAnkiLogin->Name() = "AnkiWeb Login: [" + s_api->GetAnkiCredentialsLabel() + "]";
        if (s_entryAnkiMode)
            s_entryAnkiMode->Name() = "Anki Upload Mode: [" + s_api->GetAnkiModeLabel() + "]";
        if (s_entryAnkiConnect)
            s_entryAnkiConnect->Name() = "AnkiConnect Host: [" + s_api->GetAnkiConnectLabel() + "]";
        if (s_entryAnkiSync) {
            int q = s_api->GetQueuedAnkiCount();
            s_entryAnkiSync->Name() = "Sync Queued Anki Cards (" + std::to_string(q) + " waiting)";
        }
    }

    static void UpdateSettingsEntryNames(void)
    {
        if (!s_api) return;
        OcrKeyBindings *keys = s_api->GetKeyBindings();
        if (!keys) return;
        if (s_entryLookupStyle) {
            bool snap = s_api->IsLookupSnapToWord ? s_api->IsLookupSnapToWord() : false;
            s_entryLookupStyle->Name() = snap ? "Lookup Anchor: [Word-Start]" : "Lookup Anchor: [Cursor-Forward]";
        }
        if (s_entryActivation)
            s_entryActivation->Name() = "OCR Activation: [" + s_api->KeyToString(keys->activation) + "]";
        if (s_entryLookup)
            s_entryLookup->Name() = "Word / Region Point: [" + s_api->KeyToString(keys->lookup) + "]";
        if (s_entryModeToggle)
            s_entryModeToggle->Name() = "Mode Toggle: [" + s_api->KeyToString(keys->modeToggle) + "]";
        if (s_entrySwitchScreen)
            s_entrySwitchScreen->Name() = "Screen Switch: [" + s_api->KeyToString(keys->switchScreen) + "]";
        if (s_entryAddAnki)
            s_entryAddAnki->Name() = "Add to Anki: [" + s_api->KeyToString(keys->addAnki) + "]";
        if (s_entryPrevEntry)
            s_entryPrevEntry->Name() = "Previous Match: [" + s_api->KeyToString(keys->prevEntry) + "]";
        if (s_entryNextEntry)
            s_entryNextEntry->Name() = "Next Match: [" + s_api->KeyToString(keys->nextEntry) + "]";
        if (s_entryPrevOcr)
            s_entryPrevOcr->Name() = "Previous OCR Output: [" + s_api->KeyToString(keys->prevOcr) + "]";
        if (s_entryNextOcr)
            s_entryNextOcr->Name() = "Next OCR Output: [" + s_api->KeyToString(keys->nextOcr) + "]";
        if (s_entryExitSession)
            s_entryExitSession->Name() = "Exit / Dismiss: [" + s_api->KeyToString(keys->exitSession) + "]";
    }

    static void UpdateHotReloadEntryName(void)
    {
        if (!s_entryHotReload) return;
        if (s_api && s_api->GetBuildStamp) {
            s_entryHotReload->Name() = "Hot-Reload Payload [" + std::string(s_api->GetBuildStamp()) + "]";
        } else {
            s_entryHotReload->Name() = "Hot-Reload Payload [Not Loaded]";
        }
    }

    static void RefreshAllMenuLabels(void)
    {
        UpdateOfflineModeEntryName();
        UpdateAnkiEntryName();
        UpdateSettingsEntryNames();
        UpdateHotReloadEntryName();
    }

    static bool LoadPayloadFromSd(const char *path, std::string &err)
    {
        File f;
        if (File::Open(f, path, File::READ) != File::SUCCESS) {
            err = std::string("Cannot open ") + path;
            s_lastLoadError = err;
            return false;
        }

        u64 fileSize = f.GetSize();
        if (fileSize < sizeof(OcrPayload::PayloadHeader) || fileSize > OcrPayload::kPayloadArenaSize) {
            f.Close();
            err = "Invalid payload file size";
            s_lastLoadError = err;
            return false;
        }

        OcrPayload::PayloadHeader hdr;
        if (f.Read(&hdr, sizeof(hdr)) != File::SUCCESS) {
            f.Close();
            err = "Failed reading payload header";
            s_lastLoadError = err;
            return false;
        }

        uint32_t arenaBase = (uint32_t)(uintptr_t)s_payloadArena;
        uint32_t arenaEnd = arenaBase + OcrPayload::kPayloadArenaSize;

        if (hdr.magic != OcrPayload::kPayloadMagic) {
            f.Close();
            err = "Invalid payload magic";
            s_lastLoadError = err;
            return false;
        }
        if (hdr.abiVersion != OcrPayload::kPayloadAbiVersion) {
            f.Close();
            err = "Payload ABI mismatch";
            s_lastLoadError = err;
            return false;
        }
        if (hdr.hostBuildId != Host_GetBuildId()) {
            f.Close();
            err = "Payload requires a matching Host .3gx update (restart game after updating .3gx)";
            s_lastLoadError = err;
            return false;
        }
        if (hdr.loadAddr != arenaBase ||
            hdr.imageSize < sizeof(OcrPayload::PayloadHeader) ||
            hdr.imageSize > fileSize ||
            hdr.imageSize > OcrPayload::kPayloadArenaSize ||
            hdr.bssStart < hdr.loadAddr ||
            hdr.bssEnd < hdr.bssStart ||
            hdr.bssEnd > arenaEnd ||
            hdr.initArrayStart < hdr.loadAddr ||
            hdr.initArrayEnd < hdr.initArrayStart ||
            hdr.initArrayEnd > hdr.loadAddr + hdr.imageSize ||
            hdr.entryPoint < hdr.loadAddr ||
            hdr.entryPoint >= hdr.loadAddr + hdr.imageSize) {
            f.Close();
            err = "Payload layout/bounds check failed";
            s_lastLoadError = err;
            return false;
        }

        // Tear down currently active payload before overwriting arena (preserving Host NDM/AC/SOC state)
        if (s_api != nullptr) {
            s_payloadActive.store(false, std::memory_order_release);
            if (s_api->PrepareForHotReload) {
                s_api->PrepareForHotReload();
            } else {
                s_api->Cleanup();
            }
            if (s_api->RunPayloadDestructors) {
                s_api->RunPayloadDestructors();
            }
            s_api = nullptr;
        }

        f.Seek(0, File::SET);
        if (f.Read(s_payloadArena, hdr.imageSize) != File::SUCCESS) {
            f.Close();
            err = "Failed reading payload image";
            s_lastLoadError = err;
            return false;
        }
        f.Close();

        if (hdr.bssEnd > hdr.bssStart) {
            std::memset((void *)(uintptr_t)hdr.bssStart, 0, hdr.bssEnd - hdr.bssStart);
        }

        svcFlushProcessDataCache(CUR_PROCESS_HANDLE, arenaBase, OcrPayload::kPayloadArenaSize);
        svcInvalidateEntireInstructionCache();

        typedef void (*InitFn)(void);
        for (uint32_t p = hdr.initArrayStart; p < hdr.initArrayEnd; p += sizeof(uint32_t)) {
            uint32_t fnAddr = *(const uint32_t *)(uintptr_t)p;
            if (fnAddr != 0 && fnAddr != 0xFFFFFFFFu) {
                ((InitFn)(uintptr_t)fnAddr)();
            }
        }

        OcrPayload::PayloadEntryFn entry = (OcrPayload::PayloadEntryFn)(uintptr_t)hdr.entryPoint;
        const OcrPayload::PayloadApi *api = entry();
        if (!api || api->abiVersion != OcrPayload::kPayloadAbiVersion) {
            err = "Payload entry returned incompatible API";
            s_lastLoadError = err;
            return false;
        }

        s_api = api;
        s_api->Initialize();
        s_payloadActive.store(true, std::memory_order_release);
        s_lastLoadError.clear();
        RefreshAllMenuLabels();
        return true;
    }

    static bool EnsurePayloadReady(void)
    {
        if (s_api) return true;
        std::string msg = "OCR payload is not loaded.\n\nPath: " + std::string(OcrPayload::kPayloadSdPath);
        if (!s_lastLoadError.empty()) {
            msg += "\nError: " + s_lastLoadError;
        }
        MessageBox("Payload Not Loaded", msg)();
        return false;
    }

    static void Host_UpdateFrame(void)
    {
        if (s_payloadActive.load(std::memory_order_acquire) && s_api) {
            s_api->UpdateFrame();
        }
    }

    static void OnProcessEvent(Process::Event event)
    {
        if (!s_payloadActive.load(std::memory_order_acquire) || !s_api) {
            return;
        }
        s_api->OnProcessEvent((int)event);
    }

    static void MenuEntry_OcrTest(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        std::string resultMsg;
        bool ok = s_api->TestServerConnection(resultMsg);
        MessageBox(ok ? "Server Online" : "Connection Error", resultMsg)();
    }

    static void MenuEntry_ScanQr(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        s_api->ScanQrCode();
    }

    static void MenuEntry_ToggleOfflineMode(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        if (!s_api->IsNew3DS()) {
            MessageBox("New 3DS Required",
                "On-board offline OCR requires New 3DS / New 2DS XL hardware (256 MB RAM, 804 MHz quad-core).\n\n"
                "This console is an Old 3DS/2DS, so only Online (PC Server) mode is available.")();
            return;
        }
        bool next = !s_api->IsOfflineModeEnabled();
        s_api->SetOfflineModeEnabled(next);
        UpdateOfflineModeEntryName();
        OSD::Notify(next ? "Switched to Offline N3DS Mode" : "Switched to Online Server Mode", Color::Green);
    }

    static void MenuEntry_TestOffline(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        std::string resultMsg;
        bool ok = s_api->TestOfflineAssets(resultMsg);
        MessageBox(ok ? "Offline Assets Ready" : "Offline Asset Error", resultMsg)();
    }

    static void MenuEntry_AnkiLogin(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        if (s_api->OpenAnkiCredentialsDialog()) {
            UpdateAnkiEntryName();
        }
    }

    static void MenuEntry_AnkiMode(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        if (s_api->OpenAnkiModeDialog()) {
            UpdateAnkiEntryName();
        }
    }

    static void MenuEntry_AnkiConnect(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        if (s_api->OpenAnkiConnectDialog()) {
            UpdateAnkiEntryName();
        }
    }

    static void MenuEntry_AnkiSync(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        std::string summary;
        s_api->SyncQueuedAnkiCards(summary);
        UpdateAnkiEntryName();
        MessageBox("Anki Queue Sync", summary)();
    }

    static void MenuEntry_OcrInstructions(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        MessageBox("How to Use OCR", s_api->GetInstructionsText())();
    }

    static void MenuEntry_HotReload(MenuEntry *entry)
    {
        std::string err;
        if (LoadPayloadFromSd(OcrPayload::kPayloadSdPath, err)) {
            std::string stamp = (s_api && s_api->GetBuildStamp) ? s_api->GetBuildStamp() : "ok";
            OSD::Notify("Payload hot-reloaded!", Color::Green);
            MessageBox("Hot-Reload Complete",
                "Reloaded " + std::string(OcrPayload::kPayloadSdPath) + " without restarting.\n\nBuild: " + stamp)();
        } else {
            std::string bakErr;
            if (LoadPayloadFromSd(OcrPayload::kPayloadSdBakPath, bakErr)) {
                MessageBox("Hot-Reload Failed (Restored Backup)",
                    err + "\n\nRestored previous payload from .bak.")();
            } else {
                MessageBox("Hot-Reload Failed", err)();
            }
        }
    }

    static void MenuEntry_CheckUpdates(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        bool reloadPayload = false;
        s_api->CheckForUpdatesInteractive(&reloadPayload);
        if (reloadPayload) {
            std::string err;
            if (LoadPayloadFromSd(OcrPayload::kPayloadSdPath, err)) {
                std::string stamp = (s_api && s_api->GetBuildStamp) ? s_api->GetBuildStamp() : "ok";
                OSD::Notify("Payload hot-reloaded!", Color::Green);
                MessageBox("Hot-Reload Complete",
                    "Updated payload loaded live without restarting the game!\n\nBuild: " + stamp)();
            } else {
                std::string bakErr;
                LoadPayloadFromSd(OcrPayload::kPayloadSdBakPath, bakErr);
                MessageBox("Hot-Reload Failed", err)();
            }
        }
    }

    static void EditHotkey(u32 &targetKey, const char *title, const char *notifyMsg)
    {
        if (!EnsurePayloadReady()) return;
        Hotkey hk(targetKey, title);
        hk.AskForKeys();
        if (hk.GetKeys() != 0) {
            targetKey = hk.GetKeys();
            s_api->SaveKeyBindings();
            UpdateSettingsEntryNames();
            OSD::Notify(notifyMsg, Color::Green);
        }
    }

    static void MenuEntry_ToggleLookupStyle(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        bool next = !(s_api->IsLookupSnapToWord ? s_api->IsLookupSnapToWord() : false);
        if (s_api->SetLookupSnapToWord) s_api->SetLookupSnapToWord(next);
        UpdateSettingsEntryNames();
        MessageBox("Lookup Anchor Updated",
            next
                ? "Word-Start mode enabled:\nClicking any character inside a multi-character word snaps to the start of that word (with cursor-forward matches below)."
                : "Cursor-Forward mode enabled:\nStrictly looks up from the clicked character forward, only falling back if no match starts there.")();
    }

    static void MenuEntry_SetActivation(MenuEntry *entry)   { if (s_api) EditHotkey(s_api->GetKeyBindings()->activation, "Activation Hotkey", "Activation hotkey updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetLookup(MenuEntry *entry)       { if (s_api) EditHotkey(s_api->GetKeyBindings()->lookup, "Lookup / Point Key", "Lookup key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetModeToggle(MenuEntry *entry)   { if (s_api) EditHotkey(s_api->GetKeyBindings()->modeToggle, "Mode Toggle Key", "Mode toggle key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetSwitchScreen(MenuEntry *entry) { if (s_api) EditHotkey(s_api->GetKeyBindings()->switchScreen, "Screen Switch Key", "Screen switch key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetAddAnki(MenuEntry *entry)      { if (s_api) EditHotkey(s_api->GetKeyBindings()->addAnki, "Add to Anki Key", "Anki key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetPrevEntry(MenuEntry *entry)    { if (s_api) EditHotkey(s_api->GetKeyBindings()->prevEntry, "Previous Match Key", "Previous match key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetNextEntry(MenuEntry *entry)    { if (s_api) EditHotkey(s_api->GetKeyBindings()->nextEntry, "Next Match Key", "Next match key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetPrevOcr(MenuEntry *entry)      { if (s_api) EditHotkey(s_api->GetKeyBindings()->prevOcr, "Previous OCR Key", "Previous OCR key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetNextOcr(MenuEntry *entry)      { if (s_api) EditHotkey(s_api->GetKeyBindings()->nextOcr, "Next OCR Key", "Next OCR key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetExitSession(MenuEntry *entry)  { if (s_api) EditHotkey(s_api->GetKeyBindings()->exitSession, "Exit Session Key", "Exit key updated!"); else EnsurePayloadReady(); }

    static void MenuEntry_ResetKeys(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        s_api->ResetKeyBindings();
        UpdateSettingsEntryNames();
        OSD::Notify("All OCR keys reset to default!", Color::Green);
    }

    void InitMenu(PluginMenu &menu)
    {
        s_entryOfflineMode = new MenuEntry("OCR Mode", nullptr, MenuEntry_ToggleOfflineMode,
            "Toggle between on-board Offline OCR + Dictionary (New 3DS only) and Online PC Server mode.");
        menu += s_entryOfflineMode;

        menu += new MenuEntry("Test Offline Assets & Benchmark", nullptr, MenuEntry_TestOffline,
            "Checks /luma/ocr_offline/ assets and runs a quick on-board OCR + JMdict benchmark.");

        menu += new MenuEntry("Scan Server QR Code", nullptr, MenuEntry_ScanQr,
            "Launch outer camera to scan the Server GUI QR code. Automatically saves new PSK and server IPs.");

        s_entryAnkiLogin = new MenuEntry("AnkiWeb Login", nullptr, MenuEntry_AnkiLogin,
            "Set your personal AnkiWeb email and password for this 3DS, or clear to use the server default.");
        s_entryAnkiMode = new MenuEntry("Anki Upload Mode", nullptr, MenuEntry_AnkiMode,
            "Choose direct upload mode: AnkiWeb Only, AnkiConnect Only, or either with fallback.");
        s_entryAnkiConnect = new MenuEntry("AnkiConnect Host", nullptr, MenuEntry_AnkiConnect,
            "Set PC LAN IP/port for AnkiConnect (default port 8765, or Auto to follow OCR Server IP).");
        s_entryAnkiSync = new MenuEntry("Sync Queued Anki Cards", nullptr, MenuEntry_AnkiSync,
            "Upload any queued cards from /luma/ocr_offline/anki_queue.jsonl using the active Anki upload mode.");
        menu += s_entryAnkiLogin;
        menu += s_entryAnkiMode;
        menu += s_entryAnkiConnect;
        menu += s_entryAnkiSync;

        menu += new MenuEntry("Test OCR Server Connection", nullptr, MenuEntry_OcrTest,
            "Tests TCP connection and PSK authentication with the OCR server.");

        menu += new MenuEntry("OCR Instructions & Controls", nullptr, MenuEntry_OcrInstructions,
            "View hotkeys and controls for in-game Japanese OCR and translation.");

        menu += new MenuEntry("Check for Updates", nullptr, MenuEntry_CheckUpdates,
            "Check GitHub for hot-reloadable payload, host shell, and offline asset updates.");

        s_entryHotReload = new MenuEntry("Hot-Reload Payload", nullptr, MenuEntry_HotReload,
            "Reload /luma/ocr_offline/ocr_payload.bin from SD card without restarting the game.");
        menu += s_entryHotReload;

        MenuFolder *settingsFolder = new MenuFolder("OCR Settings", "Customize button combinations and controls.");

        s_entryLookupStyle = new MenuEntry("Lookup Anchor", nullptr, MenuEntry_ToggleLookupStyle,
            "Toggle between Cursor-Forward (strictly from clicked character) and Word-Start (snap to segmented word start).");
        s_entryActivation = new MenuEntry("OCR Activation", nullptr, MenuEntry_SetActivation,
            "Press [A] to change the hotkey combination that activates OCR during gameplay.");
        s_entryLookup = new MenuEntry("Word / Region Point", nullptr, MenuEntry_SetLookup,
            "Press [A] to change the button used to look up a single word or place selection box corners.");
        s_entryModeToggle = new MenuEntry("Mode Toggle", nullptr, MenuEntry_SetModeToggle,
            "Press [A] to change the button that toggles between Single Word Lookup and Region Translation.");
        s_entrySwitchScreen = new MenuEntry("Screen Switch", nullptr, MenuEntry_SetSwitchScreen,
            "Press [A] to change the button that switches the cursor between Top and Bottom screens.");
        s_entryAddAnki = new MenuEntry("Add to Anki", nullptr, MenuEntry_SetAddAnki,
            "Press [A] to change the button that exports the active dictionary entry to Anki.");
        s_entryPrevEntry = new MenuEntry("Previous Match", nullptr, MenuEntry_SetPrevEntry,
            "Press [A] to change the button that navigates to the previous dictionary entry.");
        s_entryNextEntry = new MenuEntry("Next Match", nullptr, MenuEntry_SetNextEntry,
            "Press [A] to change the button that navigates to the next dictionary entry.");
        s_entryPrevOcr = new MenuEntry("Previous OCR Output", nullptr, MenuEntry_SetPrevOcr,
            "Press [A] to change the button that cycles to the previous differing OCR engine output.");
        s_entryNextOcr = new MenuEntry("Next OCR Output", nullptr, MenuEntry_SetNextOcr,
            "Press [A] to change the button that cycles to the next differing OCR engine output.");
        s_entryExitSession = new MenuEntry("Exit / Dismiss", nullptr, MenuEntry_SetExitSession,
            "Press [A] to change the button that closes the popup or exits OCR back to the game.");
        MenuEntry *entryReset = new MenuEntry("Reset All Keys to Default", nullptr, MenuEntry_ResetKeys,
            "Press [A] to restore all OCR keys to their default controls.");

        *settingsFolder += s_entryLookupStyle;
        *settingsFolder += s_entryActivation;
        *settingsFolder += s_entryLookup;
        *settingsFolder += s_entryModeToggle;
        *settingsFolder += s_entrySwitchScreen;
        *settingsFolder += s_entryAddAnki;
        *settingsFolder += s_entryPrevEntry;
        *settingsFolder += s_entryNextEntry;
        *settingsFolder += s_entryPrevOcr;
        *settingsFolder += s_entryNextOcr;
        *settingsFolder += s_entryExitSession;
        *settingsFolder += entryReset;

        menu += settingsFolder;
        RefreshAllMenuLabels();
    }

    int main(void)
    {
        (void)Host_GetKeepTable();
        Process::ProtectMemory((u32)(uintptr_t)s_payloadArena, sizeof(s_payloadArena),
                               MEMPERM_READ | MEMPERM_WRITE | MEMPERM_EXECUTE);

        std::string loadErr;
        if (!LoadPayloadFromSd(OcrPayload::kPayloadSdPath, loadErr)) {
            std::string bakErr;
            if (!LoadPayloadFromSd(OcrPayload::kPayloadSdBakPath, bakErr)) {
                OSD::Notify("OCR payload missing/invalid: " + loadErr, Color::Red);
            }
        }

        Process::SetProcessEventCallback(OnProcessEvent);

        PluginMenu *menu = new PluginMenu("Japanese OCR & Translation (N3DS Offline)", 1, 0, 0,
            "New 3DS Offline + Online Japanese OCR & Dictionary Client.\n\n"
            "Hotkeys:\n"
            "- In-Game: Press R + Start + Select to activate OCR.\n"
            "- Menu: Press Select to open this menu.");

        menu->SynchronizeWithFrame(true);
        menu->Callback(Host_UpdateFrame);

        InitMenu(*menu);

        if (HbBootLogIsEnabled()) {
            File logFile;
            if (File::Open(logFile, "/luma/hb_boot.log", File::WRITE | File::CREATE | File::APPEND | File::SYNC) == 0) {
                logFile.Write("[main] calling menu->Run()\n", 27);
            }
        }

        menu->Run();

        if (s_api) {
            s_payloadActive.store(false, std::memory_order_release);
            s_api->Cleanup();
            if (s_api->RunPayloadDestructors) {
                s_api->RunPayloadDestructors();
            }
            s_api = nullptr;
        }
        return 0;
    }
}
