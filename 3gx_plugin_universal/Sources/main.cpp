#include <3ds.h>
#include <CTRPluginFramework.hpp>
#include "CTRPluginFrameworkImpl/Preferences.hpp"
#include <atomic>
#include <cstdio>
#include <cstring>

#include "csvc.h"
#include "ocr_client.hpp"
#include "payload_abi.hpp"

extern "C" bool HbBootLogIsEnabled(void);
extern "C" const void * const * Host_GetKeepTable(void);

namespace CTRPluginFramework
{
    static constexpr uint32_t kDynamicPayloadBase = 0x07300000u;
    static bool s_payloadArenaMapped = false;
    static bool s_initialLoadAttempted = false;

    static const OcrPayload::PayloadApi *s_api = nullptr;
    static std::atomic<bool> s_payloadActive{false};
    static std::string s_lastLoadError;

    void PatchProcess(FwkSettings &settings)
    {
        settings.CloseMenuWithB = true;
        settings.AllowActionReplay = false;
        settings.AllowSearchEngine = false;
        settings.WaitTimeToBoot = Seconds(5.f);
        settings.UseGameHidMemory = ((Process::GetTitleID() & 0xFF000000ULL) != 0);
    }

    static MenuEntry *s_entryAnkiLogin = nullptr;
    static MenuEntry *s_entryAnkiMode = nullptr;
    static MenuEntry *s_entryAnkiConnect = nullptr;
    static MenuEntry *s_entryAnkiSync = nullptr;
    static MenuEntry *s_entryOfflineMode = nullptr;
    static MenuEntry *s_entryHotReload = nullptr;
    static MenuEntry *s_entryLookupStyle = nullptr;
    static MenuEntry *s_entryKeyProfile = nullptr;
    static MenuEntry *s_entryPluginMenuKey = nullptr;

    static MenuEntry *s_entryActivation = nullptr;
    static MenuEntry *s_entryFurigana = nullptr;
    static MenuEntry *s_entryLookup = nullptr;
    static MenuEntry *s_entryModeToggle = nullptr;
    static MenuEntry *s_entrySwitchScreen = nullptr;
    static MenuEntry *s_entryAddAnki = nullptr;
    static MenuEntry *s_entryPlayTts = nullptr;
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
        int prof = s_api->GetRuntimeProfile ? s_api->GetRuntimeProfile() : (s_api->IsNew3DS() ? 0 : 2);
        if (prof == 2 || (s_api->CanRunOfflineOcr && !s_api->CanRunOfflineOcr())) {
            s_entryOfflineMode->Name() = "OCR Mode: [Online Only (Low-Mem)]";
        } else if (prof == 0) {
            s_entryOfflineMode->Name() = s_api->IsOfflineModeEnabled()
                ? "OCR Mode: [Offline (N3DS Full)]"
                : "OCR Mode: [Online (N3DS Full)]";
        } else {
            s_entryOfflineMode->Name() = s_api->IsOfflineModeEnabled()
                ? "OCR Mode: [Offline (O3DS Stream)]"
                : "OCR Mode: [Online (O3DS Stream)]";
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

    static void SyncPluginMenuHotkeyFromKeys(void)
    {
        if (!s_api) return;
        OcrKeyBindings *keys = s_api->GetKeyBindings();
        if (!keys) return;
        if (keys->pluginMenu != 0) {
            Preferences::MenuHotkeys = keys->pluginMenu;
        } else if (Preferences::MenuHotkeys != 0) {
            keys->pluginMenu = Preferences::MenuHotkeys;
        }
    }

    static void UpdateSettingsEntryNames(void)
    {
        if (!s_api) return;
        OcrKeyBindings *keys = s_api->GetKeyBindings();
        if (!keys) return;
        if (s_entryKeyProfile) {
            bool isGame = s_api->IsGameKeyOverrideActive ? s_api->IsGameKeyOverrideActive() : false;
            if (isGame) {
                char tidBuf[32];
                u64 tid = s_api->GetCurrentTitleId ? s_api->GetCurrentTitleId() : Process::GetTitleID();
                snprintf(tidBuf, sizeof(tidBuf), "%016llX", (unsigned long long)tid);
                s_entryKeyProfile->Name() = "Shortcut Profile: [This Game (" + std::string(tidBuf) + ")]";
            } else {
                s_entryKeyProfile->Name() = "Shortcut Profile: [Master (All Games)]";
            }
        }
        if (s_entryPluginMenuKey) {
            u32 menuKey = keys->pluginMenu ? keys->pluginMenu : Preferences::MenuHotkeys;
            s_entryPluginMenuKey->Name() = "Plugin Menu Hotkey: [" + s_api->KeyToString(menuKey) + "]";
        }
        if (s_entryLookupStyle) {
            bool snap = s_api->IsLookupSnapToWord ? s_api->IsLookupSnapToWord() : false;
            s_entryLookupStyle->Name() = snap ? "Lookup Anchor: [Word-Start]" : "Lookup Anchor: [Cursor-Forward]";
        }
        if (s_entryActivation)
            s_entryActivation->Name() = "OCR Activation: [" + s_api->KeyToString(keys->activation) + "]";
        if (s_entryFurigana)
            s_entryFurigana->Name() = "Furigana Overlay: [" + s_api->KeyToString(keys->furigana) + "]";
        if (s_entryLookup)
            s_entryLookup->Name() = "Word / Region Point: [" + s_api->KeyToString(keys->lookup) + "]";
        if (s_entryModeToggle)
            s_entryModeToggle->Name() = "Mode Toggle: [" + s_api->KeyToString(keys->modeToggle) + "]";
        if (s_entrySwitchScreen)
            s_entrySwitchScreen->Name() = "Screen Switch: [" + s_api->KeyToString(keys->switchScreen) + "]";
        if (s_entryAddAnki)
            s_entryAddAnki->Name() = "Add to Anki: [" + s_api->KeyToString(keys->addAnki) + "]";
        if (s_entryPlayTts)
            s_entryPlayTts->Name() = "Play TTS Audio: [" + s_api->KeyToString(keys->playTts) + "]";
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
        SyncPluginMenuHotkeyFromKeys();
        UpdateOfflineModeEntryName();
        UpdateAnkiEntryName();
        UpdateSettingsEntryNames();
        UpdateHotReloadEntryName();
    }

    static bool EnsurePayloadArenaMapped(std::string &err)
    {
        if (s_payloadArenaMapped) return true;
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        MemOp firstOp  = n3ds ? (MemOp)(MEMOP_REGION_SYSTEM | MEMOP_ALLOC) : (MemOp)(MEMOP_REGION_APP | MEMOP_ALLOC);
        MemOp secondOp = n3ds ? (MemOp)(MEMOP_REGION_APP | MEMOP_ALLOC)    : (MemOp)(MEMOP_REGION_SYSTEM | MEMOP_ALLOC);
        u32 out = 0;
        Result rc = svcControlMemoryUnsafe(&out, kDynamicPayloadBase, OcrPayload::kPayloadArenaSize,
                                           firstOp, (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
        if (R_FAILED(rc) || out != kDynamicPayloadBase) {
            if (R_SUCCEEDED(rc) && out != 0) {
                svcControlMemoryUnsafe(nullptr, out, OcrPayload::kPayloadArenaSize, MEMOP_FREE, (MemPerm)0);
            }
            out = 0;
            rc = svcControlMemoryUnsafe(&out, kDynamicPayloadBase, OcrPayload::kPayloadArenaSize,
                                        secondOp, (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
            if (R_FAILED(rc) || out != kDynamicPayloadBase) {
                if (R_SUCCEEDED(rc) && out != 0) {
                    svcControlMemoryUnsafe(nullptr, out, OcrPayload::kPayloadArenaSize, MEMOP_FREE, (MemPerm)0);
                }
                err = "Insufficient RAM for payload arena";
                s_lastLoadError = err;
                return false;
            }
        }
        Process::ProtectMemory(kDynamicPayloadBase, OcrPayload::kPayloadArenaSize,
                               MEMPERM_READ | MEMPERM_WRITE | MEMPERM_EXECUTE);
        s_payloadArenaMapped = true;
        return true;
    }

    static bool LoadPayloadFromSd(const char *path, std::string &err)
    {
        if (!EnsurePayloadArenaMapped(err)) {
            return false;
        }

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

        uint32_t arenaBase = kDynamicPayloadBase;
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
        if (f.Read((void *)(uintptr_t)kDynamicPayloadBase, hdr.imageSize) != File::SUCCESS) {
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

    static void TryInitialPayloadLoad(void)
    {
        if (s_initialLoadAttempted) return;
        s_initialLoadAttempted = true;
        std::string loadErr;
        if (!LoadPayloadFromSd(OcrPayload::kPayloadSdPath, loadErr)) {
            std::string bakErr;
            if (!LoadPayloadFromSd(OcrPayload::kPayloadSdBakPath, bakErr)) {
                OSD::Notify("OCR payload missing/invalid: " + loadErr, Color::Red);
            }
        }
    }

    static bool EnsurePayloadReady(void)
    {
        if (!s_api && !s_initialLoadAttempted) {
            TryInitialPayloadLoad();
        }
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
        if (!s_initialLoadAttempted) {
            static int s_bootFrames = 0;
            if (++s_bootFrames >= 60) {
                TryInitialPayloadLoad();
            }
        }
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
        bool canOffline = s_api->CanRunOfflineOcr ? s_api->CanRunOfflineOcr() : s_api->IsNew3DS();
        if (!canOffline) {
            MessageBox("Low-Memory Mode",
                "Insufficient free RAM for on-board offline OCR in this game/console.\n\n"
                "Universal plugin is running in Low-Memory Online-Only mode (PC Server + Dictionary).")();
            return;
        }
        bool next = !s_api->IsOfflineModeEnabled();
        s_api->SetOfflineModeEnabled(next);
        UpdateOfflineModeEntryName();
        int prof = s_api->GetRuntimeProfile ? s_api->GetRuntimeProfile() : 0;
        OSD::Notify(next ? (prof == 0 ? "Switched to Offline N3DS Mode" : "Switched to Offline O3DS Stream Mode")
                         : "Switched to Online Server Mode", Color::Green);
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

    static void MenuEntry_ToggleKeyProfile(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        bool isGame = s_api->IsGameKeyOverrideActive ? s_api->IsGameKeyOverrideActive() : false;
        if (!isGame) {
            if (s_api->SetGameKeyOverrideEnabled && s_api->SetGameKeyOverrideEnabled(true)) {
                SyncPluginMenuHotkeyFromKeys();
                UpdateSettingsEntryNames();
                OSD::Notify("Game-specific shortcut override enabled!", Color::Green);
            } else {
                OSD::Notify("Failed to save game shortcut override", Color::Red);
            }
        } else {
            if (MessageBox("Revert to Master Shortcuts?",
                    "Delete this game's shortcut override and use Master shortcuts instead?",
                    DialogType::DialogYesNo)()) {
                if (s_api->SetGameKeyOverrideEnabled) {
                    s_api->SetGameKeyOverrideEnabled(false);
                }
                SyncPluginMenuHotkeyFromKeys();
                UpdateSettingsEntryNames();
                OSD::Notify("Reverted to Master shortcuts!", Color::Green);
            }
        }
    }

    static void MenuEntry_SetPluginMenuKey(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        OcrKeyBindings *keys = s_api->GetKeyBindings();
        if (!keys) return;
        if (keys->pluginMenu == 0) keys->pluginMenu = Preferences::MenuHotkeys;
        EditHotkey(keys->pluginMenu, "Plugin Menu Hotkey", "Plugin menu hotkey updated!");
        if (keys->pluginMenu != 0) {
            Preferences::MenuHotkeys = keys->pluginMenu;
            bool isGame = s_api->IsGameKeyOverrideActive ? s_api->IsGameKeyOverrideActive() : false;
            if (!isGame) {
                Preferences::WriteSettings();
            }
        }
    }

    static void MenuEntry_SetActivation(MenuEntry *entry)   { if (s_api) EditHotkey(s_api->GetKeyBindings()->activation, "Activation Hotkey", "Activation hotkey updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetFurigana(MenuEntry *entry)     { if (s_api) EditHotkey(s_api->GetKeyBindings()->furigana, "Furigana Overlay Hotkey", "Furigana hotkey updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetLookup(MenuEntry *entry)       { if (s_api) EditHotkey(s_api->GetKeyBindings()->lookup, "Lookup / Point Key", "Lookup key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetModeToggle(MenuEntry *entry)   { if (s_api) EditHotkey(s_api->GetKeyBindings()->modeToggle, "Mode Toggle Key", "Mode toggle key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetSwitchScreen(MenuEntry *entry) { if (s_api) EditHotkey(s_api->GetKeyBindings()->switchScreen, "Screen Switch Key", "Screen switch key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetAddAnki(MenuEntry *entry)      { if (s_api) EditHotkey(s_api->GetKeyBindings()->addAnki, "Add to Anki Key", "Anki key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetPlayTts(MenuEntry *entry)      { if (s_api) EditHotkey(s_api->GetKeyBindings()->playTts, "Play TTS Audio Key", "Play TTS Audio key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetPrevEntry(MenuEntry *entry)    { if (s_api) EditHotkey(s_api->GetKeyBindings()->prevEntry, "Previous Match Key", "Previous match key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetNextEntry(MenuEntry *entry)    { if (s_api) EditHotkey(s_api->GetKeyBindings()->nextEntry, "Next Match Key", "Next match key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetPrevOcr(MenuEntry *entry)      { if (s_api) EditHotkey(s_api->GetKeyBindings()->prevOcr, "Previous OCR Key", "Previous OCR key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetNextOcr(MenuEntry *entry)      { if (s_api) EditHotkey(s_api->GetKeyBindings()->nextOcr, "Next OCR Key", "Next OCR key updated!"); else EnsurePayloadReady(); }
    static void MenuEntry_SetExitSession(MenuEntry *entry)  { if (s_api) EditHotkey(s_api->GetKeyBindings()->exitSession, "Exit Session Key", "Exit key updated!"); else EnsurePayloadReady(); }

    static void MenuEntry_ResetKeys(MenuEntry *entry)
    {
        if (!EnsurePayloadReady()) return;
        s_api->ResetKeyBindings();
        SyncPluginMenuHotkeyFromKeys();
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

        s_entryKeyProfile = new MenuEntry("Shortcut Profile", nullptr, MenuEntry_ToggleKeyProfile,
            "Toggle between Master shortcuts (shared by all games) and a Game-Specific override for this title.");
        s_entryPluginMenuKey = new MenuEntry("Plugin Menu Hotkey", nullptr, MenuEntry_SetPluginMenuKey,
            "Press [A] to change the button/combo that opens this plugin menu (respects Master vs Game-Specific profile).");
        s_entryLookupStyle = new MenuEntry("Lookup Anchor", nullptr, MenuEntry_ToggleLookupStyle,
            "Toggle between Cursor-Forward (strictly from clicked character) and Word-Start (snap to segmented word start).");
        s_entryActivation = new MenuEntry("OCR Activation", nullptr, MenuEntry_SetActivation,
            "Press [A] to change the hotkey combination that activates OCR during gameplay.");
        s_entryFurigana = new MenuEntry("Furigana Overlay", nullptr, MenuEntry_SetFurigana,
            "Press [A] to change the hotkey combination that displays furigana over kanji on both screens.");
        s_entryLookup = new MenuEntry("Word / Region Point", nullptr, MenuEntry_SetLookup,
            "Press [A] to change the button used to look up a single word or place selection box corners.");
        s_entryModeToggle = new MenuEntry("Mode Toggle", nullptr, MenuEntry_SetModeToggle,
            "Press [A] to change the button that toggles between Single Word Lookup and Region Translation.");
        s_entrySwitchScreen = new MenuEntry("Screen Switch", nullptr, MenuEntry_SetSwitchScreen,
            "Press [A] to change the button that switches the cursor between Top and Bottom screens.");
        s_entryAddAnki = new MenuEntry("Add to Anki", nullptr, MenuEntry_SetAddAnki,
            "Press [A] to change the button that exports the active dictionary entry to Anki.");
        s_entryPlayTts = new MenuEntry("Play TTS Audio", nullptr, MenuEntry_SetPlayTts,
            "Press [A] to change the button/combo that plays on-demand TTS audio when a popup is open (Online mode).");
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

        *settingsFolder += s_entryKeyProfile;
        *settingsFolder += s_entryPluginMenuKey;
        *settingsFolder += s_entryLookupStyle;
        *settingsFolder += s_entryActivation;
        *settingsFolder += s_entryFurigana;
        *settingsFolder += s_entryLookup;
        *settingsFolder += s_entryModeToggle;
        *settingsFolder += s_entrySwitchScreen;
        *settingsFolder += s_entryAddAnki;
        *settingsFolder += s_entryPlayTts;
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

        Process::SetProcessEventCallback(OnProcessEvent);

        PluginMenu *menu = new PluginMenu("Japanese OCR & Translation (Universal)", 1, 0, 0,
            "Universal 2MiB Auto-Detect Offline + Online Japanese OCR Plugin.\n\n"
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
        if (s_payloadArenaMapped) {
            svcControlMemoryUnsafe(nullptr, kDynamicPayloadBase, OcrPayload::kPayloadArenaSize,
                                   MEMOP_FREE, (MemPerm)0);
            s_payloadArenaMapped = false;
        }
        return 0;
    }
}
