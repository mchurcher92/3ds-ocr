#ifndef OCR_CLIENT_HPP
#define OCR_CLIENT_HPP

#include <3ds.h>
#include <CTRPluginFramework.hpp>
#include <string>

namespace CTRPluginFramework
{
    // Network & Config Paths
    #define OCR_CONFIG_SD_PATH      "/luma/ocr_config.txt"
    #define OCR_PSK_SD_PATH         "/luma/ocr_psk.txt"
    #define OCR_KEYS_SD_PATH        "/luma/ocr_keys.txt"
    #define OCR_KEYS_GAME_DIR       "/luma/ocr_keys"
    #define OCR_ANKI_SD_PATH        "/luma/ocr_anki.txt"
    #define OCR_ANKI_MODE_SD_PATH   "/luma/ocr_anki_mode.cfg"
    #define OCR_DEVICE_ID_SD_PATH   "/luma/ocr_device_id.txt"
    #define OCR_OFFLINE_MODE_PATH   "/luma/ocr_offline_mode.txt"
    #define OCR_LOOKUP_MODE_PATH    "/luma/ocr_lookup_mode.txt"
    #define OCR_OFFLINE_MODEL_PATH  "/luma/ocr_offline/ocr_ppocrv4_int8.bin"
    #define OCR_OFFLINE_DET_PATH    "/luma/ocr_offline/ocr_det_int8.bin"
    #define OCR_OFFLINE_JMDICT_PATH "/luma/ocr_offline/jmdict_offline.bin"
    #define OCR_OFFLINE_KANJI_PATH  "/luma/ocr_offline/kanjidic_offline.bin"
    #define OCR_OFFLINE_FONT_PATH   "/luma/ocr_offline/font_pack.bin"
    #define OCR_OFFLINE_ANKI_PATH   "/luma/ocr_offline/anki_queue.jsonl"
    #define OCR_OFFLINE_USER_DICT_DIR "/luma/ocr_offline/user_dicts"
    #define OCR_PSK_MAX_LEN         128
    #define OCR_ANKI_MAX_LEN        256

    // Screen Dimensions & Formats
    #define SCREEN_ID_TOP           0
    #define SCREEN_ID_BOTTOM        1
    #define TOP_WIDTH               400
    #define TOP_HEIGHT              240
    #define BOT_WIDTH               320
    #define BOT_HEIGHT              240
    #define POPUP_WIDTH             320
    #define POPUP_HEIGHT            240
    #define KANJI_TALL_HEIGHT       400
    #define BPP_RGB24               3
    #define TOP_FB_RGB_SIZE         (TOP_WIDTH * TOP_HEIGHT * BPP_RGB24)
    #define BOT_FB_RGB_SIZE         (BOT_WIDTH * BOT_HEIGHT * BPP_RGB24)
    #define POPUP_RGB_SIZE          (POPUP_WIDTH * POPUP_HEIGHT * BPP_RGB24)
    #define KANJI_TALL_RGB_SIZE     (POPUP_WIDTH * KANJI_TALL_HEIGHT * BPP_RGB24)
    #define KANJI_TALL_PAYLOAD_SIZE (KANJI_TALL_RGB_SIZE + 2)  // +2 bytes: big-endian uint16 content_height

    // Protocol Navigation Commands
    #define CMD_PREV_ENTRY          0x10
    #define CMD_NEXT_ENTRY          0x11
    #define CMD_SCROLL_UP           0x12
    #define CMD_SCROLL_DOWN         0x13
    #define CMD_POS_LEFT            0x14
    #define CMD_POS_RIGHT           0x15
    #define CMD_ADD_ANKI            0x16
    #define CMD_SET_MODE            0x17
    #define CMD_SET_KEY_LABELS      0x18
    #define CMD_PREV_OCR            0x19
    #define CMD_NEXT_OCR            0x1A
    #define CMD_SET_CLIENT_CAPS     0x1B
    #define CMD_ADD_ANKI_TOP        0x1C
    #define CMD_ADD_ANKI_BOT        0x1D
    #define CMD_TRANSLATE_TOP       0x20
    #define CMD_TRANSLATE_BOT       0x21
    #define CMD_LOOKUP_KANJI        0x22
    #define CMD_ADD_ANKI_KANJI      0x23
    #define CMD_SET_ANKI_CREDS      0x24
    #define CMD_SET_DEVICE_INFO     0x25
    #define CMD_CLICK_KANJI_WIN     0x26
    #define CMD_REQUEST_FURIGANA    0x27
    #define CMD_REQUEST_TTS         0x28
    #define CMD_REQUEST_TTS_TOP     0x29
    #define CMD_REQUEST_TTS_BOT     0x2A

    // Server Response Flags (OR'd onto target_screen_id in 5-byte popup header)
    #define POPUP_BUNDLE_FLAG        0x80
    #define POPUP_STATUS_FLAG        0x40
    #define POPUP_SCREEN_BUNDLE_FLAG 0x20
    #define POPUP_KANJI_FLAG         0x10
    #define POPUP_ANKI_LOGIN_PROMPT_FLAG 0x08
    #define POPUP_FURIGANA_FLAG      0x04
    #define POPUP_AUDIO_FLAG         0x02

    // Keybindings Structure
    struct OcrKeyBindings {
        u32 activation;   // Default: Key::R | Key::Start | Key::Select
        u32 furigana;     // Default: Key::L | Key::Start | Key::Select
        u32 lookup;       // Default: Key::A
        u32 modeToggle;   // Default: Key::Select
        u32 switchScreen; // Default: Key::Y
        u32 addAnki;      // Default: Key::X
        u32 prevEntry;    // Default: Key::L
        u32 nextEntry;    // Default: Key::R
        u32 exitSession;  // Default: Key::B
        u32 prevOcr;      // Default: Key::ZL
        u32 nextOcr;      // Default: Key::ZR
        u32 playTts;      // Default: Key::Y
        u32 pluginMenu;   // Default: 0 (inherit CTRPF Preferences::MenuHotkeys)
    };

    extern OcrKeyBindings g_ocrKeys;

    // Cursor Configuration
    #define CURSOR_SIZE             7
    #define CURSOR_HALF             (CURSOR_SIZE / 2)
    #define CPAD_DEADZONE           25
    #define CPAD_SPEED_DIV          30

    // Lifecycle & Interface Functions
    void        OCR_Initialize(void);
    void        OCR_Cleanup(void);
    void        OCR_PrepareForHotReload(void);
    void        OCR_OnProcessEvent(Process::Event event);
    bool        OCR_IsSleeping(void);
    bool        OCR_EnsureNetworkReady(std::string &diag);
    bool        OCR_ShouldAbortUpdater(void);
    void        OCR_ReleaseOfflineAssetsForUpdate(void);
    void        OCR_SuspendNetwork(bool closeSoc = false, bool logEvent = true);
    void        OCR_UnlockNetwork(bool logEvent = true);
    void        OCR_RelockNetworkDeferred(void);
    bool        OCR_TestServerConnection(std::string &out_msg);
    bool        OCR_IsNew3DS(void);
    int         OCR_GetRuntimeProfile(void);
    bool        OCR_CanRunOfflineOcr(void);
    bool        OCR_IsOfflineModeEnabled(void);
    void        OCR_SetOfflineModeEnabled(bool enabled);
    bool        OCR_IsLookupSnapToWord(void);
    void        OCR_SetLookupSnapToWord(bool enabled);
    bool        OCR_TestOfflineAssets(std::string &out_msg);
    void        OCR_LaunchSession(bool furiganaMode = false);
    void        OCR_UpdateFrame(void);
    bool        OCR_ScanQrCode(void);
    bool        OCR_OpenAnkiCredentialsDialog(void);
    std::string OCR_GetAnkiCredentialsLabel(void);
    std::string OCR_GetAnkiModeLabel(void);
    bool        OCR_OpenAnkiModeDialog(void);
    std::string OCR_GetAnkiConnectLabel(void);
    bool        OCR_OpenAnkiConnectDialog(void);
    int         OCR_GetQueuedAnkiCount(void);
    void        OCR_SyncQueuedAnkiCards(std::string &summaryOut);
    void        OCR_InitKeyBindings(void);
    void        OCR_SaveKeyBindings(void);
    void        OCR_ResetKeyBindings(void);
    bool        OCR_IsGameKeyOverrideActive(void);
    bool        OCR_SetGameKeyOverrideEnabled(bool enabled);
    u64         OCR_GetCurrentTitleId(void);
    std::string OCR_KeyToString(u32 keys);
    uint8_t     OCR_KeyToCharCode(u32 k);
    std::string OCR_GetInstructionsText(void);
}

#endif // OCR_CLIENT_HPP
