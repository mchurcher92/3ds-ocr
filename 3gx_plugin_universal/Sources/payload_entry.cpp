#include "payload_abi.hpp"
#include "plugin_updater.hpp"

#ifndef HOST_BUILD_ID
#define HOST_BUILD_ID 0x00000001u
#endif

#ifndef OCR_PAYLOAD_STAMP
#define OCR_PAYLOAD_STAMP "dev"
#endif

extern "C" {
    extern char __payload_load_addr[];
    extern char __payload_image_size[];
    extern char __payload_bss_start[];
    extern char __payload_bss_end[];
    extern char __payload_init_array_start[];
    extern char __payload_init_array_end[];
}

struct PayloadDtorEntry {
    void (*fn)(void *);
    void *arg;
};

static const size_t kMaxPayloadDtors = 256;
static PayloadDtorEntry s_payloadDtors[kMaxPayloadDtors];
static size_t s_numPayloadDtors = 0;

extern "C" int __cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
    (void)dso;
    if (!fn || s_numPayloadDtors >= kMaxPayloadDtors) {
        return -1;
    }
    s_payloadDtors[s_numPayloadDtors].fn = fn;
    s_payloadDtors[s_numPayloadDtors].arg = arg;
    ++s_numPayloadDtors;
    return 0;
}

static void Payload_RunDestructors(void)
{
    while (s_numPayloadDtors > 0) {
        --s_numPayloadDtors;
        if (s_payloadDtors[s_numPayloadDtors].fn) {
            s_payloadDtors[s_numPayloadDtors].fn(s_payloadDtors[s_numPayloadDtors].arg);
        }
    }
}

static void Payload_OnProcessEvent(int event)
{
    using namespace CTRPluginFramework;
    Process::Event ev = (Process::Event)event;
    OCR_OnProcessEvent(ev);
    if (ev == Process::Event::EXIT) {
        OCR_Cleanup();
    } else if (ev == Process::Event::HOME_ENTER) {
        OCR_SuspendNetwork(false);
    } else if (ev == Process::Event::SLEEP_ENTER) {
        OCR_SuspendNetwork(true, false);
    } else if (ev == Process::Event::SWAP_ENTER) {
        OCR_UnlockNetwork();
    } else if (ev == Process::Event::HOME_EXIT ||
               ev == Process::Event::SLEEP_EXIT ||
               ev == Process::Event::SWAP_EXIT) {
        OCR_RelockNetworkDeferred();
    }
}

static void Payload_CheckForUpdatesInteractive(bool *outReloadPayload)
{
    PluginUpdater::Config cfg = {
        "universal",
        "Japanese OCR (Universal)",
        "1.0.0",
        true,
        CTRPluginFramework::OCR_ReleaseOfflineAssetsForUpdate,
        outReloadPayload
    };
    PluginUpdater::CheckForUpdatesInteractive(cfg);
}

static CTRPluginFramework::OcrKeyBindings *Payload_GetKeyBindings(void)
{
    return &CTRPluginFramework::g_ocrKeys;
}

static const char *Payload_GetBuildStamp(void)
{
    return OCR_PAYLOAD_STAMP;
}

extern "C" const OcrPayload::PayloadApi *Payload_GetApi(void)
{
    using namespace CTRPluginFramework;
    static const OcrPayload::PayloadApi kApi = {
        OcrPayload::kPayloadAbiVersion,
        OCR_Initialize,
        OCR_Cleanup,
        OCR_PrepareForHotReload,
        OCR_UpdateFrame,
        Payload_OnProcessEvent,
        OCR_TestServerConnection,
        OCR_ScanQrCode,
        OCR_IsNew3DS,
        OCR_GetRuntimeProfile,
        OCR_CanRunOfflineOcr,
        OCR_IsOfflineModeEnabled,
        OCR_SetOfflineModeEnabled,
        OCR_IsLookupSnapToWord,
        OCR_SetLookupSnapToWord,
        OCR_TestOfflineAssets,
        OCR_GetAnkiCredentialsLabel,
        OCR_GetAnkiModeLabel,
        OCR_GetAnkiConnectLabel,
        OCR_GetQueuedAnkiCount,
        OCR_OpenAnkiCredentialsDialog,
        OCR_OpenAnkiModeDialog,
        OCR_OpenAnkiConnectDialog,
        OCR_SyncQueuedAnkiCards,
        OCR_GetInstructionsText,
        Payload_CheckForUpdatesInteractive,
        Payload_GetKeyBindings,
        OCR_SaveKeyBindings,
        OCR_ResetKeyBindings,
        OCR_IsGameKeyOverrideActive,
        OCR_SetGameKeyOverrideEnabled,
        OCR_GetCurrentTitleId,
        OCR_KeyToString,
        Payload_RunDestructors,
        Payload_GetBuildStamp
    };
    return &kApi;
}

__attribute__((section(".payload_header"), used))
const OcrPayload::PayloadHeader g_payloadHeader = {
    OcrPayload::kPayloadMagic,
    OcrPayload::kPayloadAbiVersion,
    (uint32_t)HOST_BUILD_ID,
    (uint32_t)(uintptr_t)__payload_load_addr,
    (uint32_t)(uintptr_t)__payload_image_size,
    (uint32_t)(uintptr_t)__payload_bss_start,
    (uint32_t)(uintptr_t)__payload_bss_end,
    (uint32_t)(uintptr_t)__payload_init_array_start,
    (uint32_t)(uintptr_t)__payload_init_array_end,
    (uint32_t)(uintptr_t)&Payload_GetApi
};
