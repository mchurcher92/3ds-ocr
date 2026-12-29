#ifndef PAYLOAD_ABI_HPP
#define PAYLOAD_ABI_HPP

#include <3ds.h>
#include <CTRPluginFramework.hpp>
#include <cstdint>
#include <string>

#include "ocr_client.hpp"

namespace OcrPayload
{
    static const uint32_t kPayloadMagic      = 0x314C504F; // "OPL1"
    static const uint32_t kPayloadAbiVersion = 6;
    static const uint32_t kPayloadArenaSize  = 1024U * 1024U; // 1024 KiB (0x100000)
    static const char    *kPayloadSdPath     = "/luma/ocr_offline/ocr_payload.bin";
    static const char    *kPayloadSdBakPath  = "/luma/ocr_offline/ocr_payload.bin.bak";

    struct HostNetState {
        bool socInitialized;
        bool socBorrowed;
        u32  socBufferAddr;
        u32  socAliasAddr;
        u32  socBufferSize;
        bool socBufferIsHeap;
        bool ndmuInitialized;
        bool ndmuExclusive;
        bool ndmuLocked;
        bool acInitialized;
        bool networkLocked;
        Handle acConnEvent;
        bool acConnecting;
    };

    struct PayloadHeader {
        uint32_t magic;
        uint32_t abiVersion;
        uint32_t hostBuildId;
        uint32_t loadAddr;
        uint32_t imageSize;
        uint32_t bssStart;
        uint32_t bssEnd;
        uint32_t initArrayStart;
        uint32_t initArrayEnd;
        uint32_t entryPoint;
    };

    struct PayloadApi {
        uint32_t abiVersion;

        void        (*Initialize)(void);
        void        (*Cleanup)(void);
        void        (*PrepareForHotReload)(void);
        void        (*UpdateFrame)(void);
        void        (*OnProcessEvent)(int event);

        bool        (*TestServerConnection)(std::string &outMsg);
        bool        (*ScanQrCode)(void);
        bool        (*IsNew3DS)(void);
        int         (*GetRuntimeProfile)(void);
        bool        (*CanRunOfflineOcr)(void);
        bool        (*IsOfflineModeEnabled)(void);
        void        (*SetOfflineModeEnabled)(bool enabled);
        bool        (*IsLookupSnapToWord)(void);
        void        (*SetLookupSnapToWord)(bool enabled);
        bool        (*TestOfflineAssets)(std::string &outMsg);

        std::string (*GetAnkiCredentialsLabel)(void);
        std::string (*GetAnkiModeLabel)(void);
        std::string (*GetAnkiConnectLabel)(void);
        int         (*GetQueuedAnkiCount)(void);
        bool        (*OpenAnkiCredentialsDialog)(void);
        bool        (*OpenAnkiModeDialog)(void);
        bool        (*OpenAnkiConnectDialog)(void);
        void        (*SyncQueuedAnkiCards)(std::string &outSummary);

        std::string (*GetInstructionsText)(void);
        void        (*CheckForUpdatesInteractive)(bool *outReloadPayload);

        CTRPluginFramework::OcrKeyBindings *(*GetKeyBindings)(void);
        void        (*SaveKeyBindings)(void);
        void        (*ResetKeyBindings)(void);
        bool        (*IsGameKeyOverrideActive)(void);
        bool        (*SetGameKeyOverrideEnabled)(bool enabled);
        u64         (*GetCurrentTitleId)(void);
        std::string (*KeyToString)(u32 keys);

        void        (*RunPayloadDestructors)(void);
        const char *(*GetBuildStamp)(void);
    };

    typedef const PayloadApi *(*PayloadEntryFn)(void);
}

extern "C" bool Host_ProbeCoreSchedulable(int core);
extern "C" uint32_t Host_GetBuildId(void);
extern "C" OcrPayload::HostNetState *Host_GetNetState(void);

#endif // PAYLOAD_ABI_HPP
