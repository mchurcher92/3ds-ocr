#include "ocr_client.hpp"
#include "cred_store.hpp"
#include "payload_abi.hpp"
#include "csvc.h"
#include "offline_ocr.hpp"
#include "offline_dict.hpp"
#include "offline_font.hpp"
#include "furigana_font.hpp"
#include "offline_anki.hpp"
#include "sha256.h"
#include "quirc.h"
#include "csvc.h"


#include <3ds/services/ndm.h>
#include <3ds/services/ac.h>
#include <3ds/services/csnd.h>
#include <3ds/services/sslc.h>
#include <sys/socket.h>
#include <sys/iosupport.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <malloc.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdarg.h>
#include <memory>

extern "C" {
    void CTRPF_SessionIrrstBegin(void);
    void CTRPF_SessionIrrstEnd(void);
    void CTRPF_ReadCStickPosition(s16 *outX, s16 *outY);
}
#include <fcntl.h>
#include <string>
#include <algorithm>
#include <cmath>
#include <vector>
#include <unordered_map>
#include <atomic>
#include <zlib.h>
#include <CTRPluginFrameworkImpl/System/SystemImpl.hpp>

namespace CTRPluginFramework
{
    static std::atomic<bool> s_sleepOrSuspendActive{false};
    static std::atomic<int>  s_pausedOverlayDepth{0};

    struct ScopedPausedOverlay {
        bool active{false};
        explicit ScopedPausedOverlay(bool track = true) : active(track) {
            if (active) s_pausedOverlayDepth.fetch_add(1, std::memory_order_acq_rel);
        }
        ~ScopedPausedOverlay() {
            if (active) s_pausedOverlayDepth.fetch_sub(1, std::memory_order_acq_rel);
        }
    };

    static bool OCR_ShouldAbortForSleep(void)
    {
        return s_sleepOrSuspendActive.load(std::memory_order_acquire) || SystemImpl::IsSleeping();
    }

    bool OCR_IsSleeping(void)
    {
        return OCR_ShouldAbortForSleep();
    }

    bool OCR_ShouldAbortUpdater(void)
    {
        return OCR_ShouldAbortForSleep();
    }

    void OCR_OnProcessEvent(Process::Event event)
    {
        if (event == Process::Event::SLEEP_ENTER ||
            event == Process::Event::HOME_ENTER ||
            event == Process::Event::SWAP_ENTER ||
            event == Process::Event::EXIT)
        {
            s_sleepOrSuspendActive.store(true, std::memory_order_release);
            if (event == Process::Event::SLEEP_ENTER || event == Process::Event::HOME_ENTER) {
                // Set CTRPF's sleep flag early so any open CTRPF Keyboard/MessageBox also aborts immediately
                SystemImpl::AptStatus |= BIT(6);
            }
            // Wait for any active paused overlay to clean up and call Process::Play() BEFORE PLGLDR__Reply()
            for (int i = 0; i < 300 && s_pausedOverlayDepth.load(std::memory_order_acquire) > 0; ++i) {
                svcSleepThread(5000000ULL); // 5ms, max 1.5s
            }
        }
        else if (event == Process::Event::SLEEP_EXIT ||
                 event == Process::Event::HOME_EXIT ||
                 event == Process::Event::SWAP_EXIT)
        {
            s_sleepOrSuspendActive.store(false, std::memory_order_release);
        }
    }

    // Global static socket context using Luma3DS system memory allocation
#ifdef OCR_PAYLOAD_BUILD
    #define s_socInitialized  (Host_GetNetState()->socInitialized)
    #define s_socBorrowed     (Host_GetNetState()->socBorrowed)
    #define s_socBufferAddr   (Host_GetNetState()->socBufferAddr)
    #define s_socAliasAddr    (Host_GetNetState()->socAliasAddr)
    #define s_socBufferSize   (Host_GetNetState()->socBufferSize)
    #define s_socBufferIsHeap (Host_GetNetState()->socBufferIsHeap)
#else
    static bool s_socInitialized = false;
    static bool s_socBorrowed = false;
    static u32  s_socBufferAddr = 0;
    static u32  s_socAliasAddr = 0;
    static u32  s_socBufferSize = 0;
    static bool s_socBufferIsHeap = false;
#endif
    static const u32 SOC_BUFFER_SIZE_XL    = 0x100000; // 1 MB
    static const u32 SOC_BUFFER_SIZE_LARGE = 0x80000;  // 512 KB
    static const u32 SOC_BUFFER_SIZE       = 0x48000;  // 288 KB (minimum required by 3DS soc:u service)

    extern "C" {
        extern Handle SOCU_handle;
        int _net_convert_error(s32 sock_retval);
        ssize_t soc_recvfrom(int sockfd, void *buf, size_t len, int flags, struct sockaddr *src_addr, socklen_t *addrlen);
        ssize_t soc_sendto(int sockfd, const void *buf, size_t len, int flags, const struct sockaddr *dest_addr, socklen_t addrlen);
    }

    static int BorrowedSocOpen(struct _reent *r, void *fileStruct, const char *path, int flags, int mode)
    {
        (void)fileStruct; (void)path; (void)flags; (void)mode;
        r->_errno = ENOSYS;
        return -1;
    }

    static int BorrowedSocClose(struct _reent *r, void *fd)
    {
        u32 *cmdbuf = getThreadCommandBuffer();
        cmdbuf[0] = 0x000B0042;
        cmdbuf[1] = static_cast<u32>(*static_cast<int *>(fd));
        cmdbuf[2] = 0x20;
        Result ret = svcSendSyncRequest(SOCU_handle);
        if (R_FAILED(ret)) {
            r->_errno = ENODEV;
            return ret;
        }
        s32 res = static_cast<s32>(cmdbuf[1]);
        if (res == 0)
            res = _net_convert_error(static_cast<s32>(cmdbuf[2]));
        if (res < 0) {
            r->_errno = -res;
            return -1;
        }
        return 0;
    }

    static ssize_t BorrowedSocWrite(struct _reent *r, void *fd, const char *ptr, size_t len)
    {
        (void)r;
        return soc_sendto(*static_cast<int *>(fd), ptr, len, 0, nullptr, 0);
    }

    static ssize_t BorrowedSocRead(struct _reent *r, void *fd, char *ptr, size_t len)
    {
        (void)r;
        return soc_recvfrom(*static_cast<int *>(fd), ptr, len, 0, nullptr, nullptr);
    }

    static const devoptab_t s_borrowedSocDevoptab = {
        "soc",
        sizeof(int),
        BorrowedSocOpen,
        BorrowedSocClose,
        BorrowedSocWrite,
        BorrowedSocRead,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        0,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
    };

    struct HostSocSearchDiag {
        u32 hits00010044 = 0;
        u32 candAddr = 0;
        u32 candVal = 0;
        int roHits = 0;
        Handle handle = 0;
    };

    static bool OCR_IsReadableAddress(u32 addr)
    {
        if ((addr & 3) != 0 || addr < 0x00100000 || addr >= 0x08000000)
            return false;
        MemInfo mi{};
        PageInfo pi{};
        if (R_FAILED(svcQueryMemory(&mi, &pi, addr)))
            return false;
        return mi.state != MEMSTATE_FREE && (mi.perm & MEMPERM_READ) != 0;
    }

    static u32 OCR_FindFreeVa(u32 size)
    {
        const u32 ranges[3][2] = {
            { 0x07A00000, 0x07F80000 },
            { 0x07500000, 0x07A00000 },
            { 0x06000000, 0x06F80000 }
        };
        for (int r = 0; r < 3; ++r) {
            u32 addr = ranges[r][0];
            while (addr < ranges[r][1]) {
                MemInfo mi{};
                PageInfo pi{};
                if (R_FAILED(svcQueryMemory(&mi, &pi, addr))) {
                    addr += 0x10000;
                    continue;
                }
                u64 regionEnd = (u64)mi.base_addr + (u64)mi.size;
                if (mi.state == MEMSTATE_FREE && regionEnd >= (u64)addr + (u64)size) {
                    return addr;
                }
                u64 next = (regionEnd + 0xFFFULL) & ~0xFFFULL;
                if (next <= (u64)addr) next = (u64)addr + 0x1000ULL;
                if (next >= (u64)ranges[r][1]) break;
                addr = (u32)next;
            }
        }
        return 0;
    }

    static Handle OCR_FindHostSocuHandle(HostSocSearchDiag *outDiag = nullptr)
    {
        HostSocSearchDiag diag;
        const u32 textStart = 0x00100000;
        const u32 textSize = Process::GetTextSize();
        const u32 textEnd = textStart + textSize;

        // Pass 1: Scan for SOCU_Initialize command header 0x00010044 in literal pools
        for (u32 litAddr = textStart; litAddr + sizeof(u32) <= textEnd; litAddr += sizeof(u32)) {
            if (*reinterpret_cast<const u32 *>(litAddr) != 0x00010044)
                continue;

            diag.hits00010044++;
            const u32 offHi = std::min<u32>(0xFF0, litAddr - textStart);
            for (u32 off = 4; off <= offHi; off += 4) {
                const u32 ldrCmdAddr = litAddr - off;
                const u32 ldrCmdInsn = *reinterpret_cast<const u32 *>(ldrCmdAddr);
                // Match ldr r*, [pc, #off] or [pc, #-off]
                if ((ldrCmdInsn & 0x0F7F0000) != 0x051F0000)
                    continue;
                const bool uBit = (ldrCmdInsn & 0x00800000) != 0;
                const u32 target = uBit ? (ldrCmdAddr + 8 + (ldrCmdInsn & 0xFFF))
                                        : (ldrCmdAddr + 8 - (ldrCmdInsn & 0xFFF));
                if (target != litAddr)
                    continue;

                const u32 searchLo = (ldrCmdAddr >= textStart + 64) ? (ldrCmdAddr - 64) : textStart;
                const u32 searchHi = std::min(textEnd, ldrCmdAddr + 64);
                for (u32 insnAddr = searchLo; insnAddr < searchHi; insnAddr += 4) {
                    const u32 insn = *reinterpret_cast<const u32 *>(insnAddr);
                    if ((insn & 0x0F7F0000) != 0x051F0000)
                        continue;

                    const u32 reg = (insn >> 12) & 0xF;
                    const bool ptrUp = (insn & 0x00800000) != 0;
                    const u32 ptrLitAddr = ptrUp ? (insnAddr + 8 + (insn & 0xFFF))
                                                 : (insnAddr + 8 - (insn & 0xFFF));
                    if (ptrLitAddr < textStart || ptrLitAddr + sizeof(u32) > textEnd)
                        continue;

                    const u32 baseAddr = *reinterpret_cast<const u32 *>(ptrLitAddr);
                    if (baseAddr < textEnd || baseAddr >= 0x08000000)
                        continue;

                    for (u32 k = insnAddr + 4; k < std::min(textEnd, insnAddr + 64); k += 4) {
                        const u32 kInsn = *reinterpret_cast<const u32 *>(k);
                        // Match `ldr r0, [r<reg>, #imm]` (including #0)
                        if ((kInsn & 0x0F7FF000) == (0x05100000 | (reg << 16))) {
                            const bool kUp = (kInsn & 0x00800000) != 0;
                            const u32 disp = kInsn & 0xFFF;
                            const u32 handleVarAddr = kUp ? (baseAddr + disp) : (baseAddr - disp);
                            if (OCR_IsReadableAddress(handleVarAddr)) {
                                const Handle h = *reinterpret_cast<const Handle *>(handleVarAddr);
                                diag.candAddr = handleVarAddr;
                                diag.candVal = h;
                                if (h != 0) {
                                    diag.handle = h;
                                    if (outDiag) *outDiag = diag;
                                    return h;
                                }
                            }
                        }
                    }
                }
            }
        }

        // Pass 2: Scan .rodata for "soc:U" / "soc:u" used in srvGetServiceHandle(&SOCU_handle, "soc:U")
        const u32 roStart = textEnd;
        const u32 roEnd = roStart + Process::GetRoDataSize();
        for (u32 sAddr = roStart; sAddr + 6 <= roEnd; ++sAddr) {
            const char *s = reinterpret_cast<const char *>(sAddr);
            if (!(s[0] == 's' && s[1] == 'o' && s[2] == 'c' && s[3] == ':' && (s[4] == 'U' || s[4] == 'u') && s[5] == '\0'))
                continue;

            for (u32 litAddr = textStart; litAddr + sizeof(u32) <= textEnd; litAddr += sizeof(u32)) {
                if (*reinterpret_cast<const u32 *>(litAddr) != sAddr)
                    continue;
                diag.roHits++;

                const u32 offHi = std::min<u32>(0xFF0, litAddr - textStart);
                for (u32 off = 4; off <= offHi; off += 4) {
                    const u32 ldrStrAddr = litAddr - off;
                    const u32 ldrStrInsn = *reinterpret_cast<const u32 *>(ldrStrAddr);
                    if ((ldrStrInsn & 0x0F7FF000) != 0x051F1000) // ldr r1, [pc, #off]
                        continue;
                    const bool uBit = (ldrStrInsn & 0x00800000) != 0;
                    const u32 target = uBit ? (ldrStrAddr + 8 + (ldrStrInsn & 0xFFF))
                                            : (ldrStrAddr + 8 - (ldrStrInsn & 0xFFF));
                    if (target != litAddr)
                        continue;

                    const u32 searchLo = (ldrStrAddr >= textStart + 32) ? (ldrStrAddr - 32) : textStart;
                    const u32 searchHi = std::min(textEnd, ldrStrAddr + 32);
                    for (u32 insnAddr = searchLo; insnAddr < searchHi; insnAddr += 4) {
                        const u32 insn = *reinterpret_cast<const u32 *>(insnAddr);
                        if ((insn & 0x0F7FF000) != 0x051F0000) // ldr r0, [pc, #off]
                            continue;
                        const bool ptrUp = (insn & 0x00800000) != 0;
                        const u32 ptrLitAddr = ptrUp ? (insnAddr + 8 + (insn & 0xFFF))
                                                     : (insnAddr + 8 - (insn & 0xFFF));
                        if (ptrLitAddr < textStart || ptrLitAddr + sizeof(u32) > textEnd)
                            continue;
                        const u32 handleVarAddr = *reinterpret_cast<const u32 *>(ptrLitAddr);
                        if (OCR_IsReadableAddress(handleVarAddr)) {
                            const Handle h = *reinterpret_cast<const Handle *>(handleVarAddr);
                            diag.candAddr = handleVarAddr;
                            diag.candVal = h;
                            if (h != 0) {
                                diag.handle = h;
                                if (outDiag) *outDiag = diag;
                                return h;
                            }
                        }
                    }
                }
            }
        }

        if (outDiag) *outDiag = diag;
        return 0;
    }

    // Configurable server endpoints (loaded from /luma/ocr_config.txt or updated via QR code)
    static std::string s_serverLanHost = "";
    static uint16_t    s_serverLanPort = 8888;
    static std::string s_serverWanHost = "";
    static uint16_t    s_serverWanPort = 8888;
    static std::string s_lastConnectedEndpoint = "";

    struct SessionBuffer {
        u8 *ptr = nullptr;
        u32 size = 0;
        bool isSvc = false;

        SessionBuffer() = default;
        ~SessionBuffer() { Free(); }
        SessionBuffer(const SessionBuffer &) = delete;
        SessionBuffer &operator=(const SessionBuffer &) = delete;
        SessionBuffer(SessionBuffer &&o) noexcept : ptr(o.ptr), size(o.size), isSvc(o.isSvc) {
            o.ptr = nullptr;
            o.size = 0;
            o.isSvc = false;
        }
        SessionBuffer &operator=(SessionBuffer &&o) noexcept {
            if (this != &o) {
                Free();
                ptr = o.ptr;
                size = o.size;
                isSvc = o.isSvc;
                o.ptr = nullptr;
                o.size = 0;
                o.isSvc = false;
            }
            return *this;
        }

        bool Alloc(u32 vaddr, u32 reqSize, u32 fallbackVaddr = 0) {
            return AllocImpl(vaddr, reqSize, fallbackVaddr, true);
        }

        bool AllocSvcOnly(u32 vaddr, u32 reqSize, u32 fallbackVaddr = 0) {
            return AllocImpl(vaddr, reqSize, fallbackVaddr, false);
        }

        bool AllocImpl(u32 vaddr, u32 reqSize, u32 fallbackVaddr, bool allowHeapFallback) {
            u32 aligned = (reqSize + 0xFFF) & ~0xFFF;
            if (ptr) {
                if (size >= aligned) return true;
                Free();
            }
            u32 out = 0;

            auto overlapsPayloadArena = [&](u32 addr) -> bool {
                if (addr == 0) return false;
                u32 end = addr + aligned;
                if (end < addr) return true; // overflow
                return addr < 0x07400000u && end > 0x07300000u;
            };

            // Strategy 1: Dedicated memory in APP region at fixed vaddr (outside plugin heap & payload arena)
            if (vaddr != 0 && !overlapsPayloadArena(vaddr)) {
                Result r = svcControlMemoryUnsafe(&out, vaddr, aligned,
                    (MemOp)(MEMOP_REGION_APP | MEMOP_ALLOC), (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
                if (R_SUCCEEDED(r) && out != 0) {
                    ptr = (u8 *)out;
                    size = aligned;
                    isSvc = true;
                    return true;
                }
            }

            // Strategy 2: Fallback APP region address
            if (fallbackVaddr != 0 && fallbackVaddr != vaddr && !overlapsPayloadArena(fallbackVaddr)) {
                out = 0;
                Result r = svcControlMemoryUnsafe(&out, fallbackVaddr, aligned,
                    (MemOp)(MEMOP_REGION_APP | MEMOP_ALLOC), (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
                if (R_SUCCEEDED(r) && out != 0) {
                    ptr = (u8 *)out;
                    size = aligned;
                    isSvc = true;
                    return true;
                }
            }

            // Strategy 3 & 4: Scan free VA in 0x07400000..0x07F00000 (SYSTEM first, then APP)
            auto tryScanAlloc = [&](MemOp regionOp) -> bool {
                u32 scanAddr = 0x07400000u;
                while (scanAddr < 0x07F00000u) {
                    MemInfo mi;
                    PageInfo pi;
                    if (R_FAILED(svcQueryMemory(&mi, &pi, scanAddr))) break;
                    if (mi.state == MEMSTATE_FREE && mi.size >= aligned) {
                        u32 start = std::max(mi.base_addr, scanAddr);
                        u32 cand = (start + 0xFFFu) & ~0xFFFu;
                        if (cand >= start && cand + aligned >= cand &&
                            cand + aligned <= mi.base_addr + mi.size &&
                            cand + aligned <= 0x07F00000u) {
                            out = 0;
                            Result r = svcControlMemoryUnsafe(&out, cand, aligned,
                                (MemOp)(regionOp | MEMOP_ALLOC), (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
                            if (R_SUCCEEDED(r) && out != 0) {
                                ptr = (u8 *)out;
                                size = aligned;
                                isSvc = true;
                                return true;
                            }
                        }
                    }
                    u32 next = mi.base_addr + mi.size;
                    if (next <= scanAddr) break;
                    scanAddr = next;
                }
                return false;
            };

            if (tryScanAlloc(MEMOP_REGION_SYSTEM)) return true;
            if (tryScanAlloc(MEMOP_REGION_APP)) return true;

            if (!allowHeapFallback) return false;

            // Strategy 5 (Homebrew fallback): CTRPF plugin heap when RESLIMIT_COMMIT is exhausted
            void *m = memalign(0x1000, aligned);
            if (m) {
                ptr = (u8 *)m;
                size = aligned;
                isSvc = false;
                return true;
            }

            return false;
        }

        void Free() {
            if (!ptr) return;
            if (isSvc) {
                svcControlMemoryUnsafe(nullptr, (u32)ptr, size, MEMOP_FREE, (MemPerm)0);
            } else {
                free(ptr);
            }
            ptr = nullptr;
            size = 0;
            isSvc = false;
        }
    };

    struct AutoFreeSessionBuffer {
        SessionBuffer &sb;
        ~AutoFreeSessionBuffer() { sb.Free(); }
    };

    static __attribute__((noinline)) bool HeapCanFit(size_t bytes)
    {
        if (bytes == 0) return true;
        void * volatile p = malloc(bytes);
        if (!p) return false;
        *(volatile uint8_t *)p = 0;
        free((void *)p);
        return true;
    }

    static bool OCR_DiagEnabled(void)
    {
        static int cached = -1;
        if (cached < 0) {
            cached = (File::Exists("/luma/hb_debug.flag") == 1) ? 1 : 0;
        }
        return cached == 1;
    }

    static void OCR_DiagLog(const char *fmt, ...)
    {
        if (!OCR_DiagEnabled()) return;
        char line[512];
        u32 ms = (u32)(svcGetSystemTick() / 268123ULL);
        int hdrLen = snprintf(line, sizeof(line), "[%lu] ", (unsigned long)ms);
        if (hdrLen < 0) return;
        size_t pos = (size_t)hdrLen;
        if (pos < sizeof(line) - 2) {
            va_list ap;
            va_start(ap, fmt);
            int bodyLen = vsnprintf(line + pos, sizeof(line) - pos - 1, fmt, ap);
            va_end(ap);
            if (bodyLen > 0) {
                pos += std::min<size_t>((size_t)bodyLen, sizeof(line) - pos - 2);
            }
        }
        line[pos++] = '\n';
        File f;
        if (File::Open(f, "/luma/hb_logs/ocr_session.log", File::WRITE | File::APPEND | File::CREATE) == File::SUCCESS) {
            f.Write(line, pos);
            f.Close();
        }
    }

    static size_t OCR_ProbeMaxHeap(void)
    {
        for (size_t kb = 512; kb >= 16; kb -= 16) {
            if (HeapCanFit(kb * 1024)) return kb * 1024;
        }
        return 0;
    }

    static SessionBuffer s_topBuffer;
    static SessionBuffer s_botBuffer;
    static SessionBuffer s_popupBuffer;
    static SessionBuffer s_kanjiTallBuffer; // 384,000-byte tall canvas for local-scroll kanji
    static int s_kanjiScrollY;              // current scroll offset within tall buffer
    static int s_kanjiMaxScrollY;           // actual max scroll = max(0, content_height - POPUP_HEIGHT)
    static File s_sdSnapFile[2];
    static const char * const OCR_SD_SNAP_TOP_PATH = "/luma/ocr_snap_top.bin";
    static const char * const OCR_SD_SNAP_BOT_PATH = "/luma/ocr_snap_bot.bin";

    #define s_top_rgb    (s_topBuffer.ptr)
    #define s_bot_rgb    (s_botBuffer.ptr)
    #define s_popup_rgb  (s_popupBuffer.ptr)
    #define s_kanji_tall (s_kanjiTallBuffer.ptr)

    static void OCR_CloseSdSnapshots(void)
    {
        for (int i = 0; i < 2; ++i) {
            if (s_sdSnapFile[i].IsOpen()) {
                s_sdSnapFile[i].Close();
            }
        }
        File::Remove(OCR_SD_SNAP_TOP_PATH);
        File::Remove(OCR_SD_SNAP_BOT_PATH);
    }

    static void OCR_FreePopupBuffer(void)
    {
        s_popupBuffer.Free();
    }

    static void OCR_FreeKanjiBuffer(void)
    {
        s_kanjiTallBuffer.Free();
        s_kanjiScrollY = 0;
        s_kanjiMaxScrollY = 0;
    }

    static void OCR_FreeSessionBuffers(void)
    {
        s_topBuffer.Free();
        s_botBuffer.Free();
        s_popupBuffer.Free();
        s_kanjiTallBuffer.Free();
        OCR_CloseSdSnapshots();
    }

    // Parse host and port from "ip:port" or "ip" string
    static void SplitHostPort(const std::string &str, std::string &out_host, uint16_t &out_port, uint16_t default_port)
    {
        size_t colon = str.find(':');
        if (colon != std::string::npos) {
            out_host = str.substr(0, colon);
            int p = atoi(str.c_str() + colon + 1);
            out_port = (p > 0 && p <= 65535) ? (uint16_t)p : default_port;
        } else {
            out_host = str;
            out_port = default_port;
        }
    }

    static void OCR_LoadConfig(void)
    {
        File file;
        char buf[256];
        memset(buf, 0, sizeof(buf));

        if (File::Open(file, OCR_CONFIG_SD_PATH, File::READ) == File::SUCCESS) {
            u64 size = file.GetSize();
            if (size > 0 && size < sizeof(buf)) {
                file.Read(buf, (u32)size);
            }
            file.Close();
        } else {
            FILE *fp = fopen(OCR_CONFIG_SD_PATH, "r");
            if (fp) {
                fread(buf, 1, sizeof(buf) - 1, fp);
                fclose(fp);
            }
        }

        if (buf[0] != '\0') {
            std::string content(buf);
            size_t start = 0;
            while (start < content.length()) {
                size_t end = content.find_first_of("\r\n", start);
                if (end == std::string::npos) end = content.length();
                std::string line = content.substr(start, end - start);
                start = end + 1;

                if (line.compare(0, 4, "lan=") == 0) {
                    SplitHostPort(line.substr(4), s_serverLanHost, s_serverLanPort, 8888);
                } else if (line.compare(0, 4, "wan=") == 0) {
                    SplitHostPort(line.substr(4), s_serverWanHost, s_serverWanPort, 8888);
                }
            }
        }
    }

    static bool OCR_SaveConfig(const std::string &lan, const std::string &wan)
    {
        std::string cfg = "lan=" + lan + "\nwan=" + wan + "\n";
        File file;
        if (File::Open(file, OCR_CONFIG_SD_PATH, File::WRITE | File::CREATE | File::TRUNCATE) == File::SUCCESS) {
            file.Write(cfg.c_str(), cfg.length());
            file.Close();
            return true;
        }
        FILE *fp = fopen(OCR_CONFIG_SD_PATH, "w");
        if (fp) {
            fputs(cfg.c_str(), fp);
            fclose(fp);
            return true;
        }
        return false;
    }

    static bool OCR_SavePskToSd(const std::string &psk)
    {
        return CredStore::WriteFile(OCR_PSK_SD_PATH, "psk", psk + "\n");
    }

    static std::string s_ankiUser;
    static std::string s_ankiPass;
    static OfflineAnki::UploadMode s_ankiUploadMode = OfflineAnki::MODE_WEB_THEN_CONNECT;
    static std::string s_ankiConnectHost;
    static uint16_t    s_ankiConnectPort = 8765;
    static int s_activeSessionSock = -1;
    static sha256_stream_t *s_activeSessionTx = nullptr;

    static std::string TrimWhitespace(const std::string &s);
    static bool OCR_EnsureNetwork(std::string &diag);

    static void OCR_LoadAnkiModeConfig(void)
    {
        s_ankiUploadMode = OfflineAnki::MODE_WEB_THEN_CONNECT;
        s_ankiConnectHost.clear();
        s_ankiConnectPort = 8765;

        File file;
        char buf[256];
        memset(buf, 0, sizeof(buf));
        if (File::Open(file, OCR_ANKI_MODE_SD_PATH, File::READ) == File::SUCCESS) {
            u64 sz = file.GetSize();
            if (sz > 0 && sz < sizeof(buf)) file.Read(buf, (u32)sz);
            file.Close();
        } else if (FILE *fp = fopen(OCR_ANKI_MODE_SD_PATH, "r")) {
            fread(buf, 1, sizeof(buf) - 1, fp);
            fclose(fp);
        }
        if (buf[0] != '\0') {
            std::string content(buf);
            size_t start = 0;
            while (start < content.size()) {
                size_t end = content.find_first_of("\r\n", start);
                if (end == std::string::npos) end = content.size();
                std::string line = content.substr(start, end - start);
                start = end + 1;
                if (line.compare(0, 5, "mode=") == 0) {
                    int m = atoi(line.c_str() + 5);
                    if (m >= 0 && m <= 3) s_ankiUploadMode = (OfflineAnki::UploadMode)m;
                } else if (line.compare(0, 8, "connect=") == 0) {
                    std::string val = TrimWhitespace(line.substr(8));
                    if (!val.empty()) {
                        SplitHostPort(val, s_ankiConnectHost, s_ankiConnectPort, 8765);
                    }
                }
            }
        }
    }

    static void OCR_SaveAnkiModeConfig(void)
    {
        std::string cfg = "mode=" + std::to_string((int)s_ankiUploadMode) + "\n";
        if (!s_ankiConnectHost.empty()) {
            cfg += "connect=" + s_ankiConnectHost + ":" + std::to_string(s_ankiConnectPort) + "\n";
        }
        File file;
        if (File::Open(file, OCR_ANKI_MODE_SD_PATH, File::WRITE | File::CREATE | File::TRUNCATE) == File::SUCCESS) {
            file.Write(cfg.c_str(), cfg.length());
            file.Close();
        } else if (FILE *fp = fopen(OCR_ANKI_MODE_SD_PATH, "w")) {
            fputs(cfg.c_str(), fp);
            fclose(fp);
        }
    }

    std::string OCR_GetAnkiModeLabel(void)
    {
        switch (s_ankiUploadMode) {
            case OfflineAnki::MODE_ANKIWEB:         return "1. AnkiWeb Only";
            case OfflineAnki::MODE_ANKICONNECT:     return "2. AnkiConnect Only";
            case OfflineAnki::MODE_WEB_THEN_CONNECT: return "3. AnkiWeb -> Connect";
            case OfflineAnki::MODE_CONNECT_THEN_WEB: return "4. Connect -> AnkiWeb";
            default:                                return "3. AnkiWeb -> Connect";
        }
    }

    bool OCR_OpenAnkiModeDialog(void)
    {
        std::vector<std::string> opts = {
            "1. AnkiWeb Only (HTTPS)",
            "2. AnkiConnect Only (PC LAN)",
            "3. AnkiWeb -> AnkiConnect fallback",
            "4. AnkiConnect -> AnkiWeb fallback"
        };
        Keyboard kbd("Select Direct Anki Upload Mode\nCurrent: " + OCR_GetAnkiModeLabel(), opts);
        kbd.CanAbort(true);
        int choice = kbd.Open();
        if (choice < 0 || choice > 3) return false;
        s_ankiUploadMode = (OfflineAnki::UploadMode)choice;
        OCR_SaveAnkiModeConfig();
        OSD::Notify("Anki Mode: " + OCR_GetAnkiModeLabel(), Color::Green);
        return true;
    }

    std::string OCR_GetAnkiConnectLabel(void)
    {
        if (!s_ankiConnectHost.empty()) {
            return s_ankiConnectHost + ":" + std::to_string(s_ankiConnectPort);
        }
        if (!s_serverLanHost.empty()) {
            return "Auto (" + s_serverLanHost + ":8765)";
        }
        return "Unset";
    }

    bool OCR_OpenAnkiConnectDialog(void)
    {
        std::vector<std::string> opts = {
            "Set AnkiConnect Host (IP or IP:Port)",
            "Auto (Use OCR Server IP :8765)",
            "Cancel"
        };
        Keyboard menuKbd("AnkiConnect Host Settings\nCurrent: " + OCR_GetAnkiConnectLabel(), opts);
        menuKbd.CanAbort(true);
        int choice = menuKbd.Open();
        if (choice == 0) {
            std::string cur = s_ankiConnectHost.empty()
                ? (s_serverLanHost.empty() ? "192.168.1." : (s_serverLanHost + ":8765"))
                : (s_ankiConnectHost + ":" + std::to_string(s_ankiConnectPort));
            std::string out;
            Keyboard hostKbd("Enter PC AnkiConnect IP (e.g. 192.168.1.50 or 192.168.1.50:8765):");
            if (hostKbd.Open(out, cur) < 0) return false;
            out = TrimWhitespace(out);
            if (out.empty()) return false;
            SplitHostPort(out, s_ankiConnectHost, s_ankiConnectPort, 8765);
            OCR_SaveAnkiModeConfig();
            OSD::Notify("AnkiConnect: " + OCR_GetAnkiConnectLabel(), Color::Green);
            return true;
        } else if (choice == 1) {
            s_ankiConnectHost.clear();
            s_ankiConnectPort = 8765;
            OCR_SaveAnkiModeConfig();
            OSD::Notify("AnkiConnect set to Auto (Server IP)", Color::Yellow);
            return true;
        }
        return false;
    }

    int OCR_GetQueuedAnkiCount(void)
    {
        return OfflineAnki::CountQueued(OCR_OFFLINE_ANKI_PATH);
    }

    static void OCR_LoadAnkiCredentials(bool allowPinPrompt = false);

    void OCR_SyncQueuedAnkiCards(std::string &summaryOut)
    {
        std::vector<OfflineAnki::AnkiCard> queued;
        if (!OfflineAnki::LoadQueued(OCR_OFFLINE_ANKI_PATH, queued)) {
            summaryOut = "Failed to read Anki queue file.";
            return;
        }
        if (queued.empty()) {
            summaryOut = "No queued Anki cards waiting.";
            return;
        }
        CredStore::MaybePromptFirstTimePin();
        if (s_ankiUser.empty() && CredStore::HasStoredFile(OCR_ANKI_SD_PATH)) {
            OCR_LoadAnkiCredentials(true);
        }
        std::string netDiag;
        if (!OCR_EnsureNetwork(netDiag)) {
            summaryOut = "Network unavailable (" + std::to_string((int)queued.size()) + " still queued).\n" + netDiag;
            return;
        }
        OfflineAnki::UploadConfig ucfg;
        ucfg.mode = s_ankiUploadMode;
        ucfg.ankiUser = s_ankiUser;
        ucfg.ankiPass = s_ankiPass;
        ucfg.connectHost = s_ankiConnectHost.empty() ? s_serverLanHost : s_ankiConnectHost;
        ucfg.connectPort = s_ankiConnectHost.empty() ? 8765 : s_ankiConnectPort;

        std::vector<OfflineAnki::AnkiCard> remaining;
        int synced = 0;
        std::string lastErr;
        for (size_t i = 0; i < queued.size(); ++i) {
            ucfg.deckName = OfflineAnki::ResolveDeckName(queued[i].titleId, "3DS OCR");
            std::string st, err;
            if (OfflineAnki::UploadCard(queued[i], ucfg, st, err)) {
                ++synced;
            } else {
                lastErr = err;
                remaining.push_back(queued[i]);
            }
        }
        std::string wErr;
        OfflineAnki::RewriteQueue(OCR_OFFLINE_ANKI_PATH, remaining, wErr);
        if (!OCR_IsNew3DS()) {
            OfflineAnki::CloseIdleConnection();
        }
        summaryOut = "Synced " + std::to_string(synced) + "/" + std::to_string((int)queued.size()) +
                     " queued cards (" + std::to_string((int)remaining.size()) + " remaining).";
        if (!lastErr.empty() && !remaining.empty()) {
            summaryOut += "\nLast error: " + lastErr;
        }
    }

    // Forward declaration (send_encrypted_frame is defined later in this file)
    static int send_encrypted_frame(int sock, sha256_stream_t *tx, const void *buf, size_t len);

    static std::string TrimWhitespace(const std::string &s)
    {
        size_t first = s.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return "";
        size_t last = s.find_last_not_of(" \t\r\n");
        return s.substr(first, last - first + 1);
    }

    static void WipeStringBuffer(std::string &s)
    {
        if (!s.empty()) {
            crypto_wipe(&s[0], s.size());
            s.clear();
        }
    }

    static void OCR_LoadAnkiCredentials(bool allowPinPrompt)
    {
        WipeStringBuffer(s_ankiPass);
        s_ankiUser.clear();

        std::string content;
        if (CredStore::ReadFile(OCR_ANKI_SD_PATH, "anki", content, allowPinPrompt) && !content.empty()) {
            size_t start = 0;
            while (start < content.length()) {
                size_t end = content.find_first_of("\r\n", start);
                if (end == std::string::npos) end = content.length();
                std::string line = content.substr(start, end - start);
                start = end + 1;

                if (line.compare(0, 5, "user=") == 0) {
                    s_ankiUser = TrimWhitespace(line.substr(5));
                    if (s_ankiUser.size() > OCR_ANKI_MAX_LEN) {
                        s_ankiUser.resize(OCR_ANKI_MAX_LEN);
                    }
                } else if (line.compare(0, 5, "pass=") == 0) {
                    std::string p = line.substr(5);
                    while (!p.empty() && (p.back() == '\r' || p.back() == '\n')) {
                        p.pop_back();
                    }
                    if (p.size() > OCR_ANKI_MAX_LEN) {
                        p.resize(OCR_ANKI_MAX_LEN);
                    }
                    s_ankiPass = p;
                    WipeStringBuffer(p);
                }
            }
            WipeStringBuffer(content);
        }
        if (s_ankiUser.empty() || s_ankiPass.empty()) {
            WipeStringBuffer(s_ankiPass);
            s_ankiUser.clear();
        }
    }

    static bool OCR_SendAnkiCredentials(int sock, sha256_stream_t *tx)
    {
        if (sock < 0 || tx == nullptr) return false;
        if (!s_ankiUser.empty() && !s_ankiPass.empty()) {
            size_t uLen = std::min<size_t>(s_ankiUser.size(), OCR_ANKI_MAX_LEN);
            size_t pLen = std::min<size_t>(s_ankiPass.size(), OCR_ANKI_MAX_LEN);
            uint8_t hdr[5] = {
                CMD_SET_ANKI_CREDS,
                (uint8_t)((uLen >> 8) & 0xFF),
                (uint8_t)(uLen & 0xFF),
                (uint8_t)((pLen >> 8) & 0xFF),
                (uint8_t)(pLen & 0xFF)
            };
            if (send_encrypted_frame(sock, tx, hdr, sizeof(hdr)) < 0) {
                return false;
            }
            uint8_t payload[OCR_ANKI_MAX_LEN * 2];
            memcpy(payload, s_ankiUser.data(), uLen);
            memcpy(payload + uLen, s_ankiPass.data(), pLen);
            int res = send_encrypted_frame(sock, tx, payload, uLen + pLen);
            crypto_wipe(payload, sizeof(payload));
            return res >= 0;
        } else {
            uint8_t hdr[5] = { CMD_SET_ANKI_CREDS, 0, 0, 0, 0 };
            return send_encrypted_frame(sock, tx, hdr, sizeof(hdr)) >= 0;
        }
    }

    static bool OCR_SaveAnkiCredentials(const std::string &user, const std::string &pass)
    {
        WipeStringBuffer(s_ankiPass);
        s_ankiUser = user;
        s_ankiPass = pass;
        OfflineAnki::ResetCachedSession();

        bool ok = false;
        if (s_ankiUser.empty() || s_ankiPass.empty()) {
            WipeStringBuffer(s_ankiPass);
            s_ankiUser.clear();
            ok = CredStore::RemoveFile(OCR_ANKI_SD_PATH);
        } else {
            std::string cfg = "user=" + s_ankiUser + "\npass=" + s_ankiPass + "\n";
            ok = CredStore::WriteFile(OCR_ANKI_SD_PATH, "anki", cfg);
            WipeStringBuffer(cfg);
        }

        if (s_activeSessionSock >= 0 && s_activeSessionTx != nullptr) {
            OCR_SendAnkiCredentials(s_activeSessionSock, s_activeSessionTx);
        }
        return ok;
    }

    std::string OCR_GetAnkiCredentialsLabel(void)
    {
        if (s_ankiUser.empty() || s_ankiPass.empty()) {
            if (CredStore::IsPinLocked() && CredStore::HasStoredFile(OCR_ANKI_SD_PATH)) {
                return "Locked (PIN)";
            }
            return "Server Default";
        }
        if (s_ankiUser.size() > 24) {
            return s_ankiUser.substr(0, 21) + "...";
        }
        return s_ankiUser;
    }

    bool OCR_OpenAnkiCredentialsDialog(void)
    {
        CredStore::MaybePromptFirstTimePin();
        if (s_ankiUser.empty() && CredStore::HasStoredFile(OCR_ANKI_SD_PATH)) {
            OCR_LoadAnkiCredentials(true);
        }

        std::string statusLine = (!s_ankiUser.empty() && !s_ankiPass.empty())
            ? ("Current: " + s_ankiUser)
            : ((CredStore::IsPinLocked() && CredStore::HasStoredFile(OCR_ANKI_SD_PATH))
                ? "Current: Locked (PIN)"
                : "Current: Server Default");
        std::vector<std::string> opts = {
            "Set AnkiWeb Login",
            "Clear (Use Server Default)"
        };
        bool pinOn = CredStore::IsPinEnabled();
        if (pinOn) {
            opts.push_back("Change Credential PIN");
            opts.push_back("Disable Credential PIN");
        } else {
            opts.push_back("Enable Credential PIN");
        }
        opts.push_back("Cancel");

        Keyboard menuKbd("AnkiWeb Account Settings\n" + statusLine, opts);
        menuKbd.CanAbort(true);
        int choice = menuKbd.Open();
        if (choice == 0) {
            std::string newUser = s_ankiUser;
            Keyboard userKbd("Enter AnkiWeb Email / Username:");
            userKbd.CanAbort(true);
            userKbd.SetMaxLength(OCR_ANKI_MAX_LEN);
            if (userKbd.Open(newUser, s_ankiUser) < 0) {
                return false;
            }
            newUser = TrimWhitespace(newUser);
            if (newUser.empty()) {
                OSD::Notify("AnkiWeb username cannot be empty!", Color::Red);
                return false;
            }

            std::string newPass;
            Keyboard passKbd("Enter AnkiWeb Password for:\n" + newUser);
            passKbd.CanAbort(true);
            passKbd.SetMaxLength(OCR_ANKI_MAX_LEN);
            if (passKbd.Open(newPass, "") < 0) {
                WipeStringBuffer(newPass);
                return false;
            }
            if (newPass.empty()) {
                WipeStringBuffer(newPass);
                OSD::Notify("AnkiWeb password cannot be empty!", Color::Red);
                return false;
            }

            bool live = (s_activeSessionSock >= 0 && s_activeSessionTx != nullptr);
            OCR_SaveAnkiCredentials(newUser, newPass);
            WipeStringBuffer(newPass);
            OSD::Notify(live ? "AnkiWeb login updated for session!" : "AnkiWeb login saved!", Color::Green);
            return true;
        } else if (choice == 1) {
            bool live = (s_activeSessionSock >= 0 && s_activeSessionTx != nullptr);
            OCR_SaveAnkiCredentials("", "");
            OSD::Notify(live ? "Session reset to server default Anki!" : "AnkiWeb login cleared (server default)", Color::Yellow);
            return true;
        } else if (choice == 2) {
            CredStore::ConfigurePinInteractive(false);
            return true;
        } else if (pinOn && choice == 3) {
            CredStore::DisablePinInteractive();
            return true;
        }
        return false;
    }

    static bool g_gameKeyOverrideActive = false;

    OcrKeyBindings g_ocrKeys = {
        Key::R | Key::Start | Key::Select, // activation
        Key::L | Key::Start | Key::Select, // furigana
        Key::A,                            // lookup
        Key::Select,                       // modeToggle
        Key::Y,                            // switchScreen
        Key::X,                            // addAnki
        Key::L,                            // prevEntry
        Key::R,                            // nextEntry
        Key::B,                            // exitSession
        Key::ZL,                           // prevOcr
        Key::ZR,                           // nextOcr
        Key::Y,                            // playTts
        0                                  // pluginMenu (0 = inherit CTRPF Preferences::MenuHotkeys)
    };

    static u32 ParseKeyHex(const std::string &str, u32 defaultVal)
    {
        if (str.empty()) return defaultVal;
        char *end = nullptr;
        unsigned long val = strtoul(str.c_str(), &end, 0);
        if (end == str.c_str()) return defaultVal;
        return (u32)val;
    }

    u64 OCR_GetCurrentTitleId(void)
    {
        return Process::GetTitleID();
    }

    static std::string GetGameKeysSdPath(void)
    {
        char pbuf[64];
        snprintf(pbuf, sizeof(pbuf), "%s/%016llX.txt", OCR_KEYS_GAME_DIR, (unsigned long long)Process::GetTitleID());
        return std::string(pbuf);
    }

    static void SetDefaultKeyBindings(void)
    {
        g_ocrKeys.activation   = Key::R | Key::Start | Key::Select;
        g_ocrKeys.furigana     = Key::L | Key::Start | Key::Select;
        g_ocrKeys.lookup       = Key::A;
        g_ocrKeys.modeToggle   = Key::Select;
        g_ocrKeys.switchScreen = Key::Y;
        g_ocrKeys.addAnki      = Key::X;
        g_ocrKeys.prevEntry    = Key::L;
        g_ocrKeys.nextEntry    = Key::R;
        g_ocrKeys.exitSession  = Key::B;
        g_ocrKeys.prevOcr      = Key::ZL;
        g_ocrKeys.nextOcr      = Key::ZR;
        g_ocrKeys.playTts      = Key::Y;
        g_ocrKeys.pluginMenu   = 0;
    }

    static bool LoadKeyBindingsFromPath(const std::string &path)
    {
        char buf[640];
        memset(buf, 0, sizeof(buf));
        File file;
        bool ok = false;
        if (File::Open(file, path, File::READ) == File::SUCCESS) {
            u64 size = file.GetSize();
            if (size > 0 && size < sizeof(buf)) {
                if (file.Read(buf, (u32)size) == File::SUCCESS) {
                    ok = true;
                }
            }
            file.Close();
        } else {
            FILE *fp = fopen(path.c_str(), "r");
            if (fp) {
                fread(buf, 1, sizeof(buf) - 1, fp);
                fclose(fp);
                ok = true;
            }
        }
        if (!ok) return false;

        std::string content(buf);
        size_t start = 0;
        while (start < content.length()) {
            size_t end = content.find_first_of("\r\n", start);
            if (end == std::string::npos) end = content.length();
            std::string line = content.substr(start, end - start);
            start = end + 1;

            auto parseVal = [&](const std::string &prefix, u32 &target) {
                if (line.compare(0, prefix.length(), prefix) == 0) {
                    target = ParseKeyHex(line.substr(prefix.length()), target);
                }
            };
            parseVal("activation=", g_ocrKeys.activation);
            parseVal("furigana=", g_ocrKeys.furigana);
            parseVal("lookup=", g_ocrKeys.lookup);
            parseVal("modeToggle=", g_ocrKeys.modeToggle);
            parseVal("switchScreen=", g_ocrKeys.switchScreen);
            parseVal("addAnki=", g_ocrKeys.addAnki);
            parseVal("prevEntry=", g_ocrKeys.prevEntry);
            parseVal("nextEntry=", g_ocrKeys.nextEntry);
            parseVal("exitSession=", g_ocrKeys.exitSession);
            parseVal("prevOcr=", g_ocrKeys.prevOcr);
            parseVal("nextOcr=", g_ocrKeys.nextOcr);
            parseVal("playTts=", g_ocrKeys.playTts);
            parseVal("pluginMenu=", g_ocrKeys.pluginMenu);
        }
        return true;
    }

    static bool SaveKeyBindingsToPath(const std::string &path)
    {
        char buf[640];
        snprintf(buf, sizeof(buf),
            "activation=0x%08lX\n"
            "furigana=0x%08lX\n"
            "lookup=0x%08lX\n"
            "modeToggle=0x%08lX\n"
            "switchScreen=0x%08lX\n"
            "addAnki=0x%08lX\n"
            "prevEntry=0x%08lX\n"
            "nextEntry=0x%08lX\n"
            "exitSession=0x%08lX\n"
            "prevOcr=0x%08lX\n"
            "nextOcr=0x%08lX\n"
            "playTts=0x%08lX\n"
            "pluginMenu=0x%08lX\n",
            (unsigned long)g_ocrKeys.activation,
            (unsigned long)g_ocrKeys.furigana,
            (unsigned long)g_ocrKeys.lookup,
            (unsigned long)g_ocrKeys.modeToggle,
            (unsigned long)g_ocrKeys.switchScreen,
            (unsigned long)g_ocrKeys.addAnki,
            (unsigned long)g_ocrKeys.prevEntry,
            (unsigned long)g_ocrKeys.nextEntry,
            (unsigned long)g_ocrKeys.exitSession,
            (unsigned long)g_ocrKeys.prevOcr,
            (unsigned long)g_ocrKeys.nextOcr,
            (unsigned long)g_ocrKeys.playTts,
            (unsigned long)g_ocrKeys.pluginMenu);

        File file;
        if (File::Open(file, path, File::WRITE | File::CREATE | File::TRUNCATE) == File::SUCCESS) {
            file.Write(buf, strlen(buf));
            file.Close();
            return true;
        }
        FILE *fp = fopen(path.c_str(), "w");
        if (fp) {
            fputs(buf, fp);
            fclose(fp);
            return true;
        }
        return false;
    }

    void OCR_InitKeyBindings(void)
    {
        SetDefaultKeyBindings();
        LoadKeyBindingsFromPath(OCR_KEYS_SD_PATH);
        std::string gamePath = GetGameKeysSdPath();
        g_gameKeyOverrideActive = LoadKeyBindingsFromPath(gamePath);
    }

    void OCR_SaveKeyBindings(void)
    {
        if (g_gameKeyOverrideActive) {
            Directory::Create(OCR_KEYS_GAME_DIR);
            SaveKeyBindingsToPath(GetGameKeysSdPath());
        } else {
            SaveKeyBindingsToPath(OCR_KEYS_SD_PATH);
        }
    }

    bool OCR_IsGameKeyOverrideActive(void)
    {
        return g_gameKeyOverrideActive;
    }

    bool OCR_SetGameKeyOverrideEnabled(bool enabled)
    {
        if (enabled) {
            g_gameKeyOverrideActive = true;
            Directory::Create(OCR_KEYS_GAME_DIR);
            return SaveKeyBindingsToPath(GetGameKeysSdPath());
        } else {
            std::string gamePath = GetGameKeysSdPath();
            File::Remove(gamePath);
            g_gameKeyOverrideActive = false;
            OCR_InitKeyBindings();
            return true;
        }
    }

    void OCR_ResetKeyBindings(void)
    {
        SetDefaultKeyBindings();
        g_ocrKeys.pluginMenu = Key::Select;
        OCR_SaveKeyBindings();
    }

    std::string OCR_KeyToString(u32 keys)
    {
        if (keys == 0) return "None";
        std::string res;
        auto appendKey = [&](u32 k, const char *name) {
            if (keys & k) {
                if (!res.empty()) res += " + ";
                res += name;
            }
        };
        appendKey(Key::A, "A");
        appendKey(Key::B, "B");
        appendKey(Key::X, "X");
        appendKey(Key::Y, "Y");
        appendKey(Key::L, "L");
        appendKey(Key::R, "R");
        appendKey(Key::ZL, "ZL");
        appendKey(Key::ZR, "ZR");
        appendKey(Key::Start, "Start");
        appendKey(Key::Select, "Select");
        appendKey(Key::DPadUp, "D-Up");
        appendKey(Key::DPadDown, "D-Down");
        appendKey(Key::DPadLeft, "D-Left");
        appendKey(Key::DPadRight, "D-Right");
        return res.empty() ? "None" : res;
    }

    uint8_t OCR_KeyToCharCode(u32 k)
    {
        if (k & Key::Select) return 'S';
        if (k & Key::Start) return 'T';
        if (k & Key::A) return 'A';
        if (k & Key::B) return 'B';
        if (k & Key::X) return 'X';
        if (k & Key::Y) return 'Y';
        if (k & Key::L) return 'L';
        if (k & Key::R) return 'R';
        if (k & Key::ZL) return '1';
        if (k & Key::ZR) return '2';
        return 'A';
    }

    std::string OCR_GetInstructionsText(void)
    {
        std::string txt = "How to Use OCR\n\n";
        txt += "In Game:\n";
        txt += "Press [" + OCR_KeyToString(g_ocrKeys.activation) + "] anytime during gameplay to capture text.\n";
        txt += "Press [" + OCR_KeyToString(g_ocrKeys.furigana) + "] to overlay furigana above kanji on both screens.\n\n";
        txt += "Controls in OCR Mode:\n";
        txt += "- Circle Pad: Move cursor\n";
        txt += "- Touch Screen: Jump cursor to touched position\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.lookup) + "]: Single word lookup / Region point\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.modeToggle) + "]: Toggle Mode (Single Word / Region Box)\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.switchScreen) + "]: Switch Screen (Top <-> Bottom)\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.addAnki) + "]: Add current entry to Anki\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.playTts) + "]: Play TTS Audio (when popup is open, Online)\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.prevEntry) + " / " + OCR_KeyToString(g_ocrKeys.nextEntry) + "]: Cycle dictionary entries\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.prevOcr) + " / " + OCR_KeyToString(g_ocrKeys.nextOcr) + "]: Cycle differing OCR outputs\n";
        txt += "- [D-Pad]: Scroll definition & grammar notes\n";
        txt += "- [Start]: Scan Server QR Code (PSK & IPs)\n";
        txt += "- [" + OCR_KeyToString(g_ocrKeys.exitSession) + "]: Dismiss popup / Resume game\n";
        return txt;
    }

    static Mutex s_netMutex;
#ifdef OCR_PAYLOAD_BUILD
    #define s_ndmuInitialized (Host_GetNetState()->ndmuInitialized)
    #define s_ndmuExclusive   (Host_GetNetState()->ndmuExclusive)
    #define s_ndmuLocked      (Host_GetNetState()->ndmuLocked)
    #define s_acInitialized   (Host_GetNetState()->acInitialized)
    #define s_networkLocked   (Host_GetNetState()->networkLocked)
    #define s_acConnEvent     (Host_GetNetState()->acConnEvent)
    #define s_acConnecting    (Host_GetNetState()->acConnecting)
#else
    static bool s_ndmuInitialized = false;
    static bool s_ndmuExclusive = false;
    static bool s_ndmuLocked = false;
    static bool s_acInitialized = false;
    static bool s_networkLocked = false;
    static Handle s_acConnEvent = 0;
    static bool s_acConnecting = false;
#endif
    static volatile bool s_networkSuspended = false;
    static u32 s_bootFrames = 0;
    static u32 s_lockCooldownFrames = 0;
    static u32 s_lockFailures = 0;
    static u32 s_acConnFrames = 0;
    static u32 s_acRetryFrames = 0;
    static u32 s_acRetryCount = 0;

    extern "C" void HbBootLog(const char *msg);

    static void OCR_CloseAsyncConnectLocked(void)
    {
        if (s_acConnEvent != 0) {
            svcCloseHandle(s_acConnEvent);
            s_acConnEvent = 0;
        }
        s_acConnecting = false;
        s_acConnFrames = 0;
    }

    static bool OCR_IsWifiConnectedLocked(u32 *outSt = nullptr, u32 *outAp = nullptr, Result *outStRes = nullptr)
    {
        u32 st = 0;
        u32 ap = 0;
        Result stRes = s_acInitialized ? ACU_GetStatus(&st) : -1;
        Result apRes = s_acInitialized ? ACU_GetWifiStatus(&ap) : -1;
        if (outSt) *outSt = st;
        if (outAp) *outAp = ap;
        if (outStRes) *outStRes = stRes;
        return R_SUCCEEDED(stRes) && (st == 3 || (R_SUCCEEDED(apRes) && ap != 0));
    }

    static void OCR_StartAsyncConnectLocked(const char *tag)
    {
        if (!s_acInitialized || s_acConnecting || s_networkSuspended)
            return;

        u32 wifiStatus = 0;
        u32 apFlags = 0;
        Result stRes = 0;
        if (OCR_IsWifiConnectedLocked(&wifiStatus, &apFlags, &stRes)) {
            s_acRetryFrames = 0;
            s_acRetryCount = 0;
            return;
        }

        acuConfig acuConf;
        memset(&acuConf, 0, sizeof(acuConf));
        Result cfgRes = ACU_CreateDefaultConfig(&acuConf);
        if (R_FAILED(cfgRes)) {
            char buf[96];
            snprintf(buf, sizeof(buf), "[ocr] %s cfg fail r=0x%lX st=0x%lX/%lu",
                tag, (unsigned long)cfgRes, (unsigned long)stRes, (unsigned long)wifiStatus);
            HbBootLog(buf);
            return;
        }

        ACU_SetNetworkArea(&acuConf, 2);
        ACU_SetAllowApType(&acuConf, (u8)0xFF);
        ACU_SetRequestEulaVersion(&acuConf);

        Handle ev = 0;
        Result evRes = svcCreateEvent(&ev, RESET_ONESHOT);
        if (R_FAILED(evRes)) {
            char buf[96];
            snprintf(buf, sizeof(buf), "[ocr] %s ev fail r=0x%lX", tag, (unsigned long)evRes);
            HbBootLog(buf);
            return;
        }

        Result connRes = ACU_ConnectAsync(&acuConf, ev);
        if (R_SUCCEEDED(connRes)) {
            s_acConnEvent = ev;
            s_acConnecting = true;
            s_acConnFrames = 0;
            char buf[96];
            snprintf(buf, sizeof(buf), "[ocr] %s wifi async start st=0x%lX/%lu try=%lu",
                tag, (unsigned long)stRes, (unsigned long)wifiStatus, (unsigned long)s_acRetryCount);
            HbBootLog(buf);
        } else {
            svcCloseHandle(ev);
            char buf[96];
            snprintf(buf, sizeof(buf), "[ocr] %s wifi async err r=0x%lX st=%lu",
                tag, (unsigned long)connRes, (unsigned long)wifiStatus);
            HbBootLog(buf);
            if (s_acRetryCount < 5) {
                ++s_acRetryCount;
                s_acRetryFrames = 90; // retry after ~1.5s
            }
        }
    }

    // Acquire and lock NDMU infrastructure state and AC association once the game is running
    static bool OCR_LockNetwork(bool startReconnect = true)
    {
        Lock lock(s_netMutex);
        if (s_networkSuspended) return false;
        if (s_networkLocked && s_ndmuInitialized && s_ndmuExclusive && s_ndmuLocked && s_acInitialized) {
            return true;
        }

        Result ndmInitRes = 0;
        Result resumeRes = 0;
        Result exclRes = 0;
        Result ulRes = 0;
        Result lvRes = 0;
        Result lockRes = 0;
        Result acRes = 0;
        ndmExclusiveState curExcl = NDM_EXCLUSIVE_STATE_NONE;
        ndmState curNdmState = NDM_STATE_INITIAL;

        // Resume network scheduler and lock infrastructure state (prevents games like Ultra Moon from killing Wi-Fi)
        if (!s_ndmuInitialized) {
            ndmInitRes = ndmuInit();
            if (R_SUCCEEDED(ndmInitRes)) {
                s_ndmuInitialized = true;
            }
        }
        if (s_ndmuInitialized) {
            resumeRes = NDMU_ResumeScheduler();
            if (!s_ndmuExclusive) {
                exclRes = NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE);
                if (R_SUCCEEDED(exclRes)) {
                    s_ndmuExclusive = true;
                } else {
                    NDMU_GetExclusiveState(&curExcl);
                    NDMU_GetCurrentState(&curNdmState);
                    if (curExcl == NDM_EXCLUSIVE_STATE_INFRASTRUCTURE) {
                        s_ndmuExclusive = true;
                    } else {
                        // If the game entered LOCAL_COMMUNICATIONS (e=2) on wake/boot, leave it first
                        if (curExcl != NDM_EXCLUSIVE_STATE_NONE) {
                            ulRes = NDMU_UnlockState();
                            lvRes = NDMU_LeaveExclusiveState();
                            NDMU_ResumeScheduler();
                        }
                        NDMU_SuspendDaemons(NDM_DAEMON_MASK_ALL);
                        exclRes = NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE);
                        if (R_SUCCEEDED(exclRes)) {
                            s_ndmuExclusive = true;
                        } else {
                            NDMU_GetExclusiveState(&curExcl);
                            NDMU_GetCurrentState(&curNdmState);
                            if (curExcl == NDM_EXCLUSIVE_STATE_INFRASTRUCTURE) {
                                s_ndmuExclusive = true;
                            }
                        }
                    }
                }
            }
            if (s_ndmuExclusive && !s_ndmuLocked) {
                lockRes = NDMU_LockState();
                if (R_SUCCEEDED(lockRes) || lockRes == static_cast<Result>(0xC8A0680C)) {
                    s_ndmuLocked = true;
                }
            }
        }

        // Keep AC initialized to maintain active Wi-Fi association
        if (!s_acInitialized) {
            acRes = acInit();
            if (R_SUCCEEDED(acRes)) {
                s_acInitialized = true;
            }
        }

        bool ok = s_ndmuInitialized && s_ndmuExclusive && s_ndmuLocked && s_acInitialized;
        s_networkLocked = ok;

        u32 wifiStatus = 0;
        u32 apFlags = 0;
        Result stRes = 0;
        bool wifiConnected = OCR_IsWifiConnectedLocked(&wifiStatus, &apFlags, &stRes);
        char buf[180];
        snprintf(buf, sizeof(buf), "[ocr] lock ok=%d ndm=0x%lX/0x%lX/0x%lX(e=%d,s=%d,u=0x%lX,l=0x%lX)/0x%lX ac=0x%lX st=0x%lX/%lu ap=0x%lX",
            ok ? 1 : 0, (unsigned long)ndmInitRes, (unsigned long)resumeRes,
            (unsigned long)exclRes, (int)curExcl, (int)curNdmState,
            (unsigned long)ulRes, (unsigned long)lvRes, (unsigned long)lockRes,
            (unsigned long)acRes, (unsigned long)stRes, (unsigned long)wifiStatus, (unsigned long)apFlags);
        HbBootLog(buf);

        if (ok) {
            s_lockCooldownFrames = 0;
            s_lockFailures = 0;
        } else {
            ++s_lockFailures;
            s_lockCooldownFrames = 15;
        }

        if (startReconnect && ok && s_acInitialized && !wifiConnected) {
            OCR_StartAsyncConnectLocked("lock");
        }
        return ok;
    }

    static bool s_isNew3DS = false;
    static int  s_runtimeProfile = 2; // 0=N3DS Full, 1=O3DS Stream, 2=Low-Mem Online-Only
    static bool s_offlineMode = false;
    static bool s_lookupSnapToWord = false;

    static void OCR_LoadOfflineModePref(void)
    {
        {
            File lf;
            s_lookupSnapToWord = false;
            if (File::Open(lf, OCR_LOOKUP_MODE_PATH, File::READ) == 0) {
                char lbuf[16] = {0};
                s64 lsz = lf.GetSize();
                if (lsz > 0) {
                    u32 toRead = (u32)std::min<s64>(lsz, sizeof(lbuf) - 1);
                    lf.Read(lbuf, toRead);
                    s_lookupSnapToWord = (lbuf[0] == '1');
                }
            }
        }
        bool n3ds = false;
        APT_CheckNew3DS(&n3ds);
        s_isNew3DS = n3ds;

        // Detect console + memory mode via OS APPMEMTYPE (0x1FF80030) without probing RAM at boot
        const u8 appMemType = *(const volatile u8 *)0x1FF80030;
        if (n3ds) {
            s_runtimeProfile = 0; // Full N3DS Mode
        } else if (appMemType == 0) {
            s_runtimeProfile = 1; // O3DS Standard Memory (Streaming)
        } else {
            s_runtimeProfile = 2; // O3DS Extended Memory / Mode3 (Low-Mem Online-Only)
        }

        if (s_runtimeProfile == 2) {
            s_offlineMode = false;
            return;
        }
        File f;
        if (File::Open(f, OCR_OFFLINE_MODE_PATH, File::READ) == 0) {
            char buf[32] = {0};
            s64 sz = f.GetSize();
            if (sz > 0) {
                u32 toRead = (u32)std::min<s64>(sz, sizeof(buf) - 1);
                f.Read(buf, toRead);
                s_offlineMode = (strncmp(buf, "1", 1) == 0 || strncmp(buf, "offline", 7) == 0 || strncmp(buf, "OFFLINE", 7) == 0);
                return;
            }
        }
        // Default to Offline if model exists on SD card
        s_offlineMode = OfflineOcr::CheckModelFile(OCR_OFFLINE_MODEL_PATH, nullptr);
    }

    bool OCR_IsNew3DS(void) { return s_isNew3DS; }
    int  OCR_GetRuntimeProfile(void) { return s_runtimeProfile; }
    bool OCR_CanRunOfflineOcr(void) { return s_runtimeProfile != 2; }
    bool OCR_IsOfflineModeEnabled(void) { return (s_runtimeProfile != 2) && s_offlineMode; }

    void OCR_SetOfflineModeEnabled(bool enabled)
    {
        if (s_runtimeProfile == 2) {
            s_offlineMode = false;
            return;
        }
        s_offlineMode = enabled;
        File f;
        if (File::Open(f, OCR_OFFLINE_MODE_PATH, File::WRITE | File::CREATE | File::TRUNCATE) == 0) {
            const char *val = enabled ? "1\n" : "0\n";
            f.Write(val, strlen(val));
        }
    }

    bool OCR_IsLookupSnapToWord(void) { return s_lookupSnapToWord; }

    void OCR_SetLookupSnapToWord(bool enabled)
    {
        s_lookupSnapToWord = enabled;
        File f;
        if (File::Open(f, OCR_LOOKUP_MODE_PATH, File::WRITE | File::CREATE | File::TRUNCATE) == 0) {
            const char *val = enabled ? "1\n" : "0\n";
            f.Write(val, strlen(val));
        }
    }

    bool OCR_TestOfflineAssets(std::string &out_msg)
    {
        out_msg.clear();
        if (s_runtimeProfile == 2) {
            out_msg = "Mode: Low-Memory Online-Only (insufficient free RAM for offline OCR).";
            return false;
        }
        std::string modelInfo;
        bool hasModel = OfflineOcr::CheckModelFile(OCR_OFFLINE_MODEL_PATH, &modelInfo);
        out_msg += "Model: " + (hasModel ? modelInfo : "MISSING") + "\n";

        OfflineOcr::LoadedDetModel detTest;
        std::string detErr;
        bool hasDet = OfflineOcr::LoadDetModel(OCR_OFFLINE_DET_PATH, detTest, detErr);
        detTest = OfflineOcr::LoadedDetModel();
        out_msg += "DetModel: " + std::string(hasDet ? "OK (DBNet INT8)" : detErr.c_str()) + "\n";

        OfflineDict::DictionaryEngine dict;
        std::string dErr;
        bool hasDict = dict.Open(OCR_OFFLINE_JMDICT_PATH, OCR_OFFLINE_KANJI_PATH, dErr);
        out_msg += "JMdict/Kanji: " + std::string(hasDict ? "OK" : dErr.c_str()) + "\n";
        if (hasDict) {
            size_t userCnt = dict.LoadUserDictsForTitle(OCR_OFFLINE_USER_DICT_DIR, Process::GetTitleID());
            out_msg += "User Dict: " + std::to_string(userCnt) + " keys\n";
        }

        OfflineFont::FontPack fp;
        std::string fErr;
        bool hasFont = fp.Open(OCR_OFFLINE_FONT_PATH, fErr);
        out_msg += "FontPack: " + std::string(hasFont ? "OK" : fErr.c_str()) + "\n";

        u64 dictMs = 0, fontMs = 0, ocrMs = 0;
        if (hasDict) {
            u64 td0 = svcGetSystemTick();
            std::vector<OfflineDict::DictEntry> ents;
            if (dict.LookupWordAt("食べませんでした", 0, ents) && !ents.empty()) {
                dictMs = (svcGetSystemTick() - td0) / 268123;
                out_msg += "Dict lookup: " + std::to_string((unsigned long long)dictMs) + " ms (" + ents[0].headword + ")\n";
            }
        }
        if (hasFont) {
            u64 tf0 = svcGetSystemTick();
            std::unordered_map<uint64_t, OfflineFont::GlyphData> gcache;
            std::string ascii;
            for (char c = 0x20; c < 0x7F; ++c) ascii.push_back(c);
            fp.LoadGlyphsForText(0, ascii, gcache);
            fp.LoadGlyphsForText(1, "食べませんでした 【たべる】", gcache);
            fontMs = (svcGetSystemTick() - tf0) / 268123;
            out_msg += "Font load: " + std::to_string((unsigned long long)fontMs) + " ms (" + std::to_string(gcache.size()) + " glyphs)\n";
        }
        if (hasModel) {
            u64 t0 = svcGetSystemTick();
            std::vector<float> dummy(3 * 48 * 160, 0.0f);
            OfflineOcr::OcrLine line;
            std::string oErr;
            bool ok = OfflineOcr::RunPreprocessed(dummy.data(), 160, OCR_OFFLINE_MODEL_PATH, line, oErr);
            ocrMs = (svcGetSystemTick() - t0) / 268123;
            out_msg += "OCR bench (W=160): " + std::string(ok ? (std::to_string((unsigned long long)ocrMs) + " ms") : oErr);
            if (ok) {
                out_msg += "\nTotal: " + std::to_string((unsigned long long)(ocrMs + dictMs + fontMs)) + " ms";
            }
        }
        int q = OfflineAnki::CountQueued(OCR_OFFLINE_ANKI_PATH);
        out_msg += "\nQueued Anki cards: " + std::to_string(q);
        return hasModel && hasDict && hasFont;
    }

    void OCR_Initialize(void)
    {
        static bool s_initialized = false;
        if (s_initialized) return;
        s_initialized = true;

        // Defer NDMU/AC locking until the game finishes nnMain boot and begins rendering frames
        OCR_LoadConfig();
        OCR_LoadAnkiCredentials(false);
        OCR_LoadAnkiModeConfig();
        OCR_InitKeyBindings();
        OCR_LoadOfflineModePref();
    }

    static bool OCR_CloseSocLocked(bool allowBorrowed)
    {
        if (!s_socInitialized)
            return false;

        if (s_socBorrowed) {
            if (!allowBorrowed)
                return false;
            if (FindDevice("soc:") >= 0) {
                RemoveDevice("soc:");
            }
            SOCU_handle = 0;
            s_socBorrowed = false;
            s_socInitialized = false;
            return true;
        }

        socExit();
        if (s_socBufferAddr) {
            u32 freeSz = s_socBufferSize ? s_socBufferSize : SOC_BUFFER_SIZE;
            if (s_socAliasAddr) {
                svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, s_socAliasAddr, freeSz);
                s_socAliasAddr = 0;
            }
            if (s_socBufferIsHeap) {
                free((void *)s_socBufferAddr);
            } else {
                svcControlMemoryUnsafe(nullptr, s_socBufferAddr, freeSz, MEMOP_FREE, (MemPerm)0);
            }
            s_socBufferAddr = 0;
            s_socBufferSize = 0;
            s_socBufferIsHeap = false;
        }
        s_socInitialized = false;
        return true;
    }

    void OCR_SuspendNetwork(bool closeSoc, bool logEvent)
    {
        s_networkSuspended = true;
        __dmb();

        Lock lock(s_netMutex);
        bool hadConn = s_acConnecting;
        bool closedSoc = closeSoc ? OCR_CloseSocLocked(false) : false;
        if (closeSoc) OfflineAnki::ResetCachedSession();
        OCR_CloseAsyncConnectLocked();
        s_lockCooldownFrames = 0;
        s_acRetryFrames = 0;

        if (logEvent) {
            char buf[96];
            snprintf(buf, sizeof(buf), "[ocr] suspend ndm=%d ac=%d lock=%d soc=%d conn=%d",
                s_ndmuInitialized ? 1 : 0, s_acInitialized ? 1 : 0, s_ndmuLocked ? 1 : 0,
                closedSoc ? 1 : 0, hadConn ? 1 : 0);
            HbBootLog(buf);
        }
    }

    void OCR_UnlockNetwork(bool logEvent)
    {
        s_networkSuspended = true;
        __dmb();

        Lock lock(s_netMutex);
        bool hadNdm = s_ndmuInitialized;
        bool hadAc = s_acInitialized;
        bool hadConn = s_acConnecting;
        bool closedSoc = OCR_CloseSocLocked(false);
        Result r1 = 0, r2 = 0;

        OCR_CloseAsyncConnectLocked();

        if (s_ndmuInitialized) {
            if (s_ndmuLocked) {
                r1 = NDMU_UnlockState();
                s_ndmuLocked = false;
            }
            if (s_ndmuExclusive) {
                r2 = NDMU_LeaveExclusiveState();
                s_ndmuExclusive = false;
            }
            ndmuExit();
            s_ndmuInitialized = false;
        }
        if (s_acInitialized) {
            acExit();
            s_acInitialized = false;
        }
        s_networkLocked = false;
        s_lockCooldownFrames = 0;
        s_acRetryFrames = 0;

        if (logEvent) {
            char buf[96];
            snprintf(buf, sizeof(buf), "[ocr] unlock ndm=%d ac=%d soc=%d conn=%d r=0x%lX/0x%lX",
                hadNdm ? 1 : 0, hadAc ? 1 : 0, closedSoc ? 1 : 0, hadConn ? 1 : 0, (unsigned long)r1, (unsigned long)r2);
            HbBootLog(buf);
        }
    }

    void OCR_RelockNetworkDeferred(void)
    {
        Lock lock(s_netMutex);
        s_bootFrames = 0;
        s_lockCooldownFrames = 0;
        s_lockFailures = 0;
        s_acRetryFrames = 0;
        s_acRetryCount = 0;
        s_networkLocked = false;
        __dmb();
        s_networkSuspended = false;
    }

    void OCR_Cleanup(void)
    {
        {
            Lock lock(s_netMutex);
            OfflineAnki::ResetCachedSession();
            OCR_CloseSocLocked(true);
        }
        OCR_UnlockNetwork();
        WipeStringBuffer(s_ankiPass);
        s_ankiUser.clear();
        CredStore::LockSession();
        OCR_FreeSessionBuffers();
        OfflineOcr::ShutdownThreads();
    }

    void OCR_PrepareForHotReload(void)
    {
        {
            Lock lock(s_netMutex);
            OfflineAnki::ResetCachedSession();
        }
        WipeStringBuffer(s_ankiPass);
        s_ankiUser.clear();
        CredStore::LockSession();
        OCR_FreeSessionBuffers();
        OfflineOcr::ShutdownThreads();
    }

    void OCR_ReleaseOfflineAssetsForUpdate(void)
    {
        OfflineAnki::ResetCachedSession();
        OCR_FreeSessionBuffers();
    }

    static size_t OCR_LoadPskFromSd(char *out_psk, size_t max_len)
    {
        if (!out_psk || max_len == 0) return 0;
        std::string plain;
        if (!CredStore::ReadFile(OCR_PSK_SD_PATH, "psk", plain, true)) {
            return 0;
        }
        while (!plain.empty() && (plain.back() == '\r' || plain.back() == '\n' ||
                                  plain.back() == ' '  || plain.back() == '\t')) {
            plain.pop_back();
        }
        size_t len = std::min(plain.size(), max_len - 1);
        if (len > 0) {
            std::memcpy(out_psk, plain.data(), len);
        }
        out_psk[len] = '\0';
        if (!plain.empty()) {
            crypto_wipe(&plain[0], plain.size());
            plain.clear();
        }
        return len;
    }

    static bool s_userCancelEnabled = false;
    static bool s_userCancelled = false;

    static bool OCR_CheckUserCancel(void)
    {
        if (!s_userCancelEnabled) return false;
        if (s_userCancelled) return true;
        Controller::Update();
        if (Controller::IsKeysDown(g_ocrKeys.exitSession) || Controller::IsKeysDown(Key::B)) {
            s_userCancelled = true;
            return true;
        }
        return false;
    }

    static bool OCR_ShouldAbortNet(void)
    {
        return OCR_ShouldAbortForSleep() || OCR_CheckUserCancel();
    }

    static int send_all(int sock, const void *buf, size_t len)
    {
        const uint8_t *p = (const uint8_t *)buf;
        size_t total = 0;
        while (total < len) {
            if (OCR_ShouldAbortNet()) return -1;
            struct pollfd pfd;
            pfd.fd = sock;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 50);
            if (pr == 0) continue;
            if (pr < 0) return -1;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
            size_t chunk = len - total;
            if (chunk > 0x4000) chunk = 0x4000;
            ssize_t n = send(sock, p + total, chunk, 0);
            if (n <= 0) return -1;
            total += (size_t)n;
        }
        return 0;
    }

    static int recv_all(int sock, void *buf, size_t len)
    {
        uint8_t *p = (uint8_t *)buf;
        size_t total = 0;
        while (total < len) {
            if (OCR_ShouldAbortNet()) return -1;
            struct pollfd pfd;
            pfd.fd = sock;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 50);
            if (pr == 0) continue;
            if (pr < 0) return -1;
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) && !(pfd.revents & POLLIN)) return -1;
            size_t chunk = len - total;
            if (chunk > 0x4000) chunk = 0x4000;
            ssize_t n = recv(sock, p + total, chunk, 0);
            if (n <= 0) return -1;
            total += (size_t)n;
        }
        return 0;
    }

    static int send_encrypted_frame(int sock, sha256_stream_t *tx, const void *plaintext, size_t len)
    {
        const uint8_t *src = (const uint8_t *)plaintext;
        uint8_t chunk[512];
        uint8_t aad[9];
        uint8_t full_mac[32];
        hmac_sha256_ctx_t hctx;

        aad[0] = tx->dir;
        store_be64(&aad[1], tx->seq++);

        hmac_sha256_init(&hctx, tx->mac_key, 32);
        hmac_sha256_update(&hctx, aad, sizeof(aad));

        size_t offset = 0;
        while (offset < len) {
            size_t n = (len - offset > sizeof(chunk)) ? sizeof(chunk) : (len - offset);
            memcpy(chunk, src + offset, n);
            sha256_stream_xor(tx, chunk, n);
            hmac_sha256_update(&hctx, chunk, n);
            if (send_all(sock, chunk, n) < 0) {
                crypto_wipe(chunk, sizeof(chunk));
                crypto_wipe(&hctx, sizeof(hctx));
                return -1;
            }
            offset += n;
        }

        hmac_sha256_final(&hctx, full_mac);
        int res = send_all(sock, full_mac, STREAM_MAC_SIZE);
        crypto_wipe(chunk, sizeof(chunk));
        crypto_wipe(full_mac, sizeof(full_mac));
        return res;
    }

    static int send_encrypted_frame_from_file(int sock, sha256_stream_t *tx, File &fp, size_t len)
    {
        if (!fp.IsOpen() || fp.Seek(0, File::SET) != File::SUCCESS) return -1;
        uint8_t chunk[512];
        uint8_t aad[9];
        uint8_t full_mac[32];
        hmac_sha256_ctx_t hctx;

        aad[0] = tx->dir;
        store_be64(&aad[1], tx->seq++);

        hmac_sha256_init(&hctx, tx->mac_key, 32);
        hmac_sha256_update(&hctx, aad, sizeof(aad));

        size_t offset = 0;
        while (offset < len) {
            size_t n = (len - offset > sizeof(chunk)) ? sizeof(chunk) : (len - offset);
            if (fp.Read(chunk, n) != File::SUCCESS) {
                crypto_wipe(chunk, sizeof(chunk));
                crypto_wipe(&hctx, sizeof(hctx));
                return -1;
            }
            sha256_stream_xor(tx, chunk, n);
            hmac_sha256_update(&hctx, chunk, n);
            if (send_all(sock, chunk, n) < 0) {
                crypto_wipe(chunk, sizeof(chunk));
                crypto_wipe(&hctx, sizeof(hctx));
                return -1;
            }
            offset += n;
        }

        hmac_sha256_final(&hctx, full_mac);
        int res = send_all(sock, full_mac, STREAM_MAC_SIZE);
        crypto_wipe(chunk, sizeof(chunk));
        crypto_wipe(full_mac, sizeof(full_mac));
        return res;
    }

    static int recv_encrypted_frame(int sock, sha256_stream_t *rx, uint8_t *buf, size_t len)
    {
        uint8_t recv_mac[STREAM_MAC_SIZE];
        uint8_t calc_mac[32];
        uint8_t aad[9];
        hmac_sha256_ctx_t hctx;

        if (recv_all(sock, buf, len) < 0) return -1;
        if (recv_all(sock, recv_mac, STREAM_MAC_SIZE) < 0) return -1;

        aad[0] = rx->dir;
        store_be64(&aad[1], rx->seq++);

        hmac_sha256_init(&hctx, rx->mac_key, 32);
        hmac_sha256_update(&hctx, aad, sizeof(aad));
        hmac_sha256_update(&hctx, buf, len);
        hmac_sha256_final(&hctx, calc_mac);

        if (crypto_verify_16(recv_mac, calc_mac) != 0) {
            crypto_wipe(buf, len);
            crypto_wipe(calc_mac, sizeof(calc_mac));
            return -1;
        }

        sha256_stream_xor(rx, buf, len);
        crypto_wipe(calc_mac, sizeof(calc_mac));
        return 0;
    }

    static bool DrainEncryptedPayload(int sock, sha256_stream_t *rx, uint32_t payloadSize)
    {
        uint8_t recv_mac[STREAM_MAC_SIZE];
        uint8_t calc_mac[32];
        uint8_t aad[9];
        uint8_t drainBuf[1024];
        hmac_sha256_ctx_t hctx;

        aad[0] = rx->dir;
        store_be64(&aad[1], rx->seq++);

        hmac_sha256_init(&hctx, rx->mac_key, 32);
        hmac_sha256_update(&hctx, aad, sizeof(aad));

        uint32_t rem = payloadSize;
        while (rem > 0) {
            uint32_t chunk = (rem < (uint32_t)sizeof(drainBuf)) ? rem : (uint32_t)sizeof(drainBuf);
            if (recv_all(sock, drainBuf, chunk) < 0) return false;
            hmac_sha256_update(&hctx, drainBuf, chunk);
            sha256_stream_xor(rx, drainBuf, chunk);
            rem -= chunk;
        }
        if (recv_all(sock, recv_mac, STREAM_MAC_SIZE) < 0) return false;
        hmac_sha256_final(&hctx, calc_mac);

        bool ok = (crypto_verify_16(recv_mac, calc_mac) == 0);
        crypto_wipe(calc_mac, sizeof(calc_mac));
        return ok;
    }

    static bool OCR_GenerateEphemeralSecret(uint8_t out_secret[32])
    {
        static uint32_t session_counter = 0;
        struct {
            uint8_t   hw_rng[32];
            uint64_t  sys_tick;
            uint64_t  os_time;
            uint32_t  counter;
            uintptr_t stack_addr;
        } entropy;

        memset(&entropy, 0, sizeof(entropy));
        bool got_hw_rng = false;
        if (R_SUCCEEDED(psInit())) {
            if (R_SUCCEEDED(PS_GenerateRandomBytes(entropy.hw_rng, sizeof(entropy.hw_rng)))) {
                got_hw_rng = true;
            }
            psExit();
        }
        if (!got_hw_rng && R_SUCCEEDED(sslcInit(0))) {
            if (R_SUCCEEDED(sslcGenerateRandomData(entropy.hw_rng, sizeof(entropy.hw_rng)))) {
                got_hw_rng = true;
            }
            sslcExit();
        }
        if (!got_hw_rng) {
            static bool s_warnedWeakRng = false;
            if (!s_warnedWeakRng) {
                s_warnedWeakRng = true;
                OSD::Notify("Security: 3DS HW RNG unavailable; aborting connect", Color::Red);
            }
            crypto_wipe(&entropy, sizeof(entropy));
            return false;
        }

        entropy.sys_tick = svcGetSystemTick();
        entropy.os_time = osGetTime();
        entropy.counter = ++session_counter;
        entropy.stack_addr = (uintptr_t)&entropy;

        sha256_compute((const uint8_t *)&entropy, sizeof(entropy), out_secret);
        crypto_wipe(&entropy, sizeof(entropy));
        return true;
    }

    static int OCR_ConnectHost(const char *ip_str, uint16_t port, int timeout_ms, int &out_err)
    {
        out_err = 0;
        struct sockaddr_in serverAddr;
        memset(&serverAddr, 0, sizeof(serverAddr));
        serverAddr.sin_family = AF_INET;
        serverAddr.sin_port = htons(port);
        serverAddr.sin_addr.s_addr = inet_addr(ip_str);
        if (serverAddr.sin_addr.s_addr == INADDR_NONE) {
            out_err = EINVAL;
            return -1;
        }

        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            out_err = errno;
            return -1;
        }

        // Set non-blocking mode for fast connection timeout
        int flags = fcntl(sock, F_GETFL, 0);
        if (flags >= 0) {
            fcntl(sock, F_SETFL, flags | O_NONBLOCK);
        }

        int res = connect(sock, (struct sockaddr *)&serverAddr, sizeof(serverAddr));
        if (res < 0) {
            if (errno == EINPROGRESS || errno == EWOULDBLOCK || errno == EAGAIN) {
                int remaining_ms = timeout_ms;
                int pollRes = 0;
                struct pollfd pfd;
                pfd.fd = sock;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                while (remaining_ms > 0) {
                    if (OCR_ShouldAbortNet()) {
                        out_err = ECANCELED;
                        closesocket(sock);
                        return -1;
                    }
                    int slice = (remaining_ms > 50) ? 50 : remaining_ms;
                    pfd.revents = 0;
                    pollRes = poll(&pfd, 1, slice);
                    if (pollRes != 0) break;
                    remaining_ms -= slice;
                }
                if (pollRes > 0) {
                    if (pfd.revents & (POLLERR | POLLHUP)) {
                        int sockErr = 0;
                        socklen_t len = sizeof(sockErr);
                        getsockopt(sock, SOL_SOCKET, SO_ERROR, &sockErr, &len);
                        out_err = (sockErr != 0) ? (sockErr < 0 ? -sockErr : sockErr) : ECONNREFUSED;
                        closesocket(sock);
                        return -1;
                    }
                    if (pfd.revents & POLLOUT) {
                        int sockErr = 0;
                        socklen_t len = sizeof(sockErr);
                        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &sockErr, &len) == 0) {
                            // On Nintendo 3DS, sockErr retains raw -26 (SOC EINPROGRESS) upon connect completion
                            if (sockErr != 0 && sockErr != -26 && sockErr != EINPROGRESS) {
                                out_err = (sockErr < 0) ? -sockErr : sockErr;
                                closesocket(sock);
                                return -1;
                            }
                        }
                        // Connection established!
                    } else {
                        out_err = ETIMEDOUT;
                        closesocket(sock);
                        return -1;
                    }
                } else if (pollRes == 0) {
                    out_err = ETIMEDOUT;
                    closesocket(sock);
                    return -1;
                } else {
                    out_err = errno;
                    closesocket(sock);
                    return -1;
                }
            } else {
                out_err = errno;
                closesocket(sock);
                return -1;
            }
        }

        // Restore blocking mode for payload transfer
        if (flags >= 0) {
            fcntl(sock, F_SETFL, flags);
        }

        return sock;
    }

    // Ensure soc:U is initialized with an active IP
    static bool OCR_EnsureNetwork(std::string &diag)
    {
        // 1. Ensure config loaded and NDMU infrastructure lock is active
        OCR_Initialize();
        OCR_LockNetwork(false);

        Handle pendingConnEvent = 0;
        bool needConnect = false;
        {
            Lock lock(s_netMutex);

            // 2. If the game already suspended network scheduling, resume it
            if (!s_ndmuInitialized) {
                if (R_SUCCEEDED(ndmuInit())) {
                    s_ndmuInitialized = true;
                }
            }
            if (s_ndmuInitialized) {
                NDMU_ResumeScheduler();
                if (!s_ndmuExclusive) {
                    if (R_SUCCEEDED(NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE))) {
                        s_ndmuExclusive = true;
                    }
                }
                if (s_ndmuExclusive && !s_ndmuLocked) {
                    Result lr = NDMU_LockState();
                    if (R_SUCCEEDED(lr) || lr == static_cast<Result>(0xC8A0680C)) {
                        s_ndmuLocked = true;
                    }
                }
            }

            // Force active Wi-Fi connection if disconnected (bypasses Pokemon / offline game Wi-Fi blocks)
            if (!s_acInitialized) {
                if (R_SUCCEEDED(acInit())) {
                    s_acInitialized = true;
                }
            }
            if (s_acConnecting && s_acConnEvent != 0) {
                // Transfer handle ownership out of mutex so KeepThreadMain never blocks during WaitSynchronization
                pendingConnEvent = s_acConnEvent;
                s_acConnEvent = 0;
                s_acConnecting = false;
                s_acConnFrames = 0;
            }
            needConnect = s_acInitialized;
        }

        if (pendingConnEvent != 0) {
            for (int i = 0; i < 120; ++i) {
                if (OCR_ShouldAbortNet()) break;
                if (R_SUCCEEDED(svcWaitSynchronization(pendingConnEvent, 50000000ULL))) break;
            }
            svcCloseHandle(pendingConnEvent);
        }

        if (needConnect && !OCR_ShouldAbortNet()) {
            bool needStart = false;
            {
                Lock lock(s_netMutex);
                needStart = s_acInitialized && !OCR_IsWifiConnectedLocked();
            }
            if (needStart) {
                acuConfig acuConf;
                memset(&acuConf, 0, sizeof(acuConf));
                if (R_SUCCEEDED(ACU_CreateDefaultConfig(&acuConf))) {
                    ACU_SetNetworkArea(&acuConf, 2);
                    ACU_SetAllowApType(&acuConf, (u8)0xFF);
                    ACU_SetRequestEulaVersion(&acuConf);

                    Handle connEvent = 0;
                    if (R_SUCCEEDED(svcCreateEvent(&connEvent, RESET_ONESHOT))) {
                        Result cr = -1;
                        Result wr = -1;
                        {
                            Lock lock(s_netMutex);
                            if (s_acInitialized && !s_networkSuspended) {
                                cr = ACU_ConnectAsync(&acuConf, connEvent);
                            }
                        }
                        if (R_SUCCEEDED(cr)) {
                            // Wait up to 6 seconds for Wi-Fi association in 50ms slices so sleep aborts immediately
                            for (int i = 0; i < 120; ++i) {
                                if (OCR_ShouldAbortNet()) break;
                                wr = svcWaitSynchronization(connEvent, 50000000ULL);
                                if (R_SUCCEEDED(wr)) break;
                            }
                        }
                        svcCloseHandle(connEvent);
                        u32 postSt = 0;
                        u32 postAp = 0;
                        u32 lastErr = 0;
                        Result postRes = 0;
                        bool connected = false;
                        {
                            Lock lock(s_netMutex);
                            connected = OCR_IsWifiConnectedLocked(&postSt, &postAp, &postRes);
                        }
                        if (!connected) {
                            ACU_GetLastErrorCode(&lastErr);
                            u32 detailErr = 0;
                            ACU_GetLastDetailErrorCode(&detailErr);
                            char buf[128];
                            snprintf(buf, sizeof(buf), "[ocr] ensure wifi cr=0x%lX wr=0x%lX st=0x%lX/%lu ap=0x%lX err=0x%lX/%lX",
                                (unsigned long)cr, (unsigned long)wr, (unsigned long)postRes,
                                (unsigned long)postSt, (unsigned long)postAp,
                                (unsigned long)lastErr, (unsigned long)detailErr);
                            HbBootLog(buf);
                        }
                    }
                }
            }
            // Retain open session handle to ac:u so Wi-Fi does not get torn down
        }

        // 3. If soc was initialized but interface dropped, reinitialize
        if (s_socInitialized && !s_socBorrowed && (u32)gethostid() == 0) {
            OCR_CloseSocLocked(false);
        }

        if (!s_socInitialized) {
            u32 outAddr = 0;
            Result memRes = 0;
            Result socRes = 0;
            HostSocSearchDiag socDiag;
            int addDevRes = -99;

            auto tryBorrowHostSoc = [&]() {
                Handle hostSoc = OCR_FindHostSocuHandle(&socDiag);
                if (hostSoc != 0) {
                    SOCU_handle = hostSoc;
                    int existingDev = FindDevice("soc:");
                    addDevRes = (existingDev >= 0) ? existingDev : AddDevice(&s_borrowedSocDevoptab);
                    if (addDevRes >= 0) {
                        s_socBorrowed = true;
                        s_socInitialized = true;
                    } else {
                        SOCU_handle = 0;
                    }
                }
            };

            auto trySocControlMem = [&](u32 addr, MemOp region, u32 bufSize) {
                if (addr == 0 || s_socInitialized || socRes == static_cast<Result>(0xC8A0700B))
                    return;
                outAddr = addr;
                memRes = svcControlMemoryUnsafe(&outAddr, addr, bufSize,
                    (MemOp)(region | MEMOP_ALLOC), (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
                if (R_SUCCEEDED(memRes)) {
                    socRes = socInit((u32 *)addr, bufSize);
                    if (R_SUCCEEDED(socRes)) {
                        s_socBufferAddr = addr;
                        s_socAliasAddr = 0;
                        s_socBufferSize = bufSize;
                        s_socBufferIsHeap = false;
                        s_socBorrowed = false;
                        s_socInitialized = true;
                    } else {
                        svcControlMemoryUnsafe(nullptr, addr, bufSize, MEMOP_FREE, (MemPerm)0);
                        outAddr = 0;
                        if (socRes == static_cast<Result>(0xC8A0700B))
                            tryBorrowHostSoc();
                    }
                }
            };

            // Strategies 1-3: Outside plugin heap using dynamic free VA scan (avoiding 10 MiB plugin block)
            // On Old 3DS, cap at SOC_BUFFER_SIZE (288 KiB) so MEMOP_REGION_SYSTEM keeps ~736 KiB free
            // for session screen/kanji buffers in standard 64 MiB titles (e.g. Pokemon Y).
            const bool isN3ds = OCR_IsNew3DS();
            const u32 svcSizes[3] = { SOC_BUFFER_SIZE_XL, SOC_BUFFER_SIZE_LARGE, SOC_BUFFER_SIZE };
            const int svcStart = isN3ds ? 0 : 2;
            for (int si = svcStart; si < 3 && !s_socInitialized && socRes != static_cast<Result>(0xC8A0700B); ++si) {
                u32 sz = svcSizes[si];
                trySocControlMem(OCR_FindFreeVa(sz), MEMOP_REGION_APP, sz);
                trySocControlMem(OCR_FindFreeVa(sz), MEMOP_REGION_SYSTEM, sz);
            }

            // Strategy 4 (Homebrew fallback): CTRPF plugin heap + MAPEXFLAGS_PRIVATE alias
            if (!s_socInitialized && socRes != static_cast<Result>(0xC8A0700B)) {
                Result mapRes = 0;
                const u32 heapSizes[2] = { SOC_BUFFER_SIZE_LARGE, SOC_BUFFER_SIZE };
                const int heapStart = isN3ds ? 0 : 1;
                for (int hi = heapStart; hi < 2 && !s_socInitialized && socRes != static_cast<Result>(0xC8A0700B); ++hi) {
                    u32 sz = heapSizes[hi];
                    void *heapSocBuf = memalign(0x1000, sz);
                    if (heapSocBuf) {
                        u32 aliasVa = OCR_FindFreeVa(sz);
                        if (aliasVa != 0) {
                            mapRes = svcMapProcessMemoryEx(CUR_PROCESS_HANDLE, aliasVa, CUR_PROCESS_HANDLE,
                                                           (u32)heapSocBuf, sz, MAPEXFLAGS_PRIVATE);
                        }
                        if (aliasVa != 0 && R_SUCCEEDED(mapRes)) {
                            socRes = socInit((u32 *)aliasVa, sz);
                            if (R_SUCCEEDED(socRes)) {
                                s_socBufferAddr = (u32)heapSocBuf;
                                s_socAliasAddr = aliasVa;
                                s_socBufferSize = sz;
                                s_socBufferIsHeap = true;
                                s_socBorrowed = false;
                                s_socInitialized = true;
                            } else {
                                svcUnmapProcessMemoryEx(CUR_PROCESS_HANDLE, aliasVa, sz);
                                free(heapSocBuf);
                                if (socRes == static_cast<Result>(0xC8A0700B))
                                    tryBorrowHostSoc();
                            }
                        } else {
                            socRes = socInit((u32 *)heapSocBuf, sz);
                            if (R_SUCCEEDED(socRes)) {
                                s_socBufferAddr = (u32)heapSocBuf;
                                s_socAliasAddr = 0;
                                s_socBufferSize = sz;
                                s_socBufferIsHeap = true;
                                s_socBorrowed = false;
                                s_socInitialized = true;
                            } else {
                                free(heapSocBuf);
                                if (socRes == static_cast<Result>(0xC8A0700B))
                                    tryBorrowHostSoc();
                            }
                        }
                    }
                }
            }

            if (!s_socInitialized) {
                char buf[128];
                snprintf(buf, sizeof(buf),
                    "socInit failed: 0x%08lX (mem: 0x%08lX)\nhost=0x%lX h=%lu r=%d c=0x%lX v=0x%lX dev=%d\n",
                    (unsigned long)socRes, (unsigned long)memRes,
                    (unsigned long)socDiag.handle, (unsigned long)socDiag.hits00010044, socDiag.roHits,
                    (unsigned long)socDiag.candAddr, (unsigned long)socDiag.candVal, addDevRes);
                diag += buf;
                return false;
            }
        }

        // Wait up to 3 seconds for DHCP IP to become available in socket stack
        u32 finalIp = 0;
        for (int retry = 0; retry < 30; ++retry) {
            finalIp = (u32)gethostid();
            if (finalIp != 0 && finalIp != 0xFFFFFFFF && (finalIp & 0xFF) != 0) break;
            svcSleepThread(100000000ULL); // 100ms
        }

        if (finalIp == 0 || finalIp == 0xFFFFFFFF || (finalIp & 0xFF) == 0) {
            diag += "Warning: 3DS WiFi not connected (0.0.0.0)\n";
        }

        return true;
    }

    bool OCR_EnsureNetworkReady(std::string &diag)
    {
        if (!OCR_EnsureNetwork(diag)) return false;
        u32 ip = (u32)gethostid();
        if (ip == 0 || ip == 0xFFFFFFFF || (ip & 0xFF) == 0) {
            if (diag.empty()) diag = "3DS Wi-Fi is not connected (no IP address).";
            return false;
        }
        return true;
    }

    static int OCR_ConnectServer(std::string *out_diag = nullptr)
    {
        std::string diag = "";
        s_lastConnectedEndpoint = "";

        if (!OCR_EnsureNetwork(diag)) {
            if (out_diag) *out_diag = diag;
            return -1;
        }

        u32 hostIp = (u32)gethostid();
        struct in_addr in;
        in.s_addr = hostIp;
        std::string myIpStr = inet_ntoa(in);

        diag += "3DS IP: " + myIpStr + "\n";
        int lastErr = 0;

        // Check if 3DS and LAN host appear to be on the same /24 subnet
        bool sameSubnet = false;
        if (!s_serverLanHost.empty()) {
            in_addr_t lanAddr = inet_addr(s_serverLanHost.c_str());
            if (lanAddr != INADDR_NONE) {
                if ((hostIp & 0x00FFFFFF) == (lanAddr & 0x00FFFFFF)) {
                    sameSubnet = true;
                }
            }
        }

        // Fast LAN timeout: 1500ms if on same subnet, 800ms if on a foreign subnet (e.g. mobile hotspot)
        int lanTimeout = sameSubnet ? 1500 : 800;

        // 1. Try LAN host first if configured
        if (!s_serverLanHost.empty()) {
            diag += "LAN " + s_serverLanHost + ":" + std::to_string(s_serverLanPort) + " -> ";
            int sock = OCR_ConnectHost(s_serverLanHost.c_str(), s_serverLanPort, lanTimeout, lastErr);
            if (sock >= 0) {
                s_lastConnectedEndpoint = s_serverLanHost + ":" + std::to_string(s_serverLanPort);
                diag += "OK\n";
                if (out_diag) *out_diag = diag;
                return sock;
            }
            diag += "ERR " + std::to_string(lastErr) + " (" + strerror(lastErr) + ")\n";
        }
        if (OCR_ShouldAbortNet()) {
            if (out_diag) *out_diag = diag;
            return -1;
        }

        // 2. Fallback to external WAN host with 5000ms timeout
        if (!s_serverWanHost.empty() && s_serverWanHost != s_serverLanHost) {
            diag += "WAN " + s_serverWanHost + ":" + std::to_string(s_serverWanPort) + " -> ";
            int sock = OCR_ConnectHost(s_serverWanHost.c_str(), s_serverWanPort, 5000, lastErr);
            if (sock >= 0) {
                s_lastConnectedEndpoint = s_serverWanHost + ":" + std::to_string(s_serverWanPort);
                diag += "OK\n";
                if (out_diag) *out_diag = diag;
                return sock;
            }
            diag += "ERR " + std::to_string(lastErr) + " (" + strerror(lastErr) + ")\n";
        }

        if (s_serverLanHost.empty() && s_serverWanHost.empty()) {
            diag += "No Server IP configured! Scan QR code first.\n";
        }

        if (out_diag) *out_diag = diag;
        return -1;
    }

    static bool OCR_PerformHandshake(int sock, sha256_stream_t *tx, sha256_stream_t *rx)
    {
        char pskBuf[OCR_PSK_MAX_LEN];
        size_t pskLen = OCR_LoadPskFromSd(pskBuf, sizeof(pskBuf));
        if (pskLen == 0) return false;

        uint8_t s_pub[X25519_KEY_SIZE];
        if (recv_all(sock, s_pub, X25519_KEY_SIZE) < 0) {
            crypto_wipe(pskBuf, sizeof(pskBuf));
            return false;
        }

        uint8_t c_priv[X25519_KEY_SIZE];
        uint8_t c_pub[X25519_KEY_SIZE];
        uint8_t shared_secret[X25519_KEY_SIZE];

        if (!OCR_GenerateEphemeralSecret(c_priv)) {
            crypto_wipe(pskBuf, sizeof(pskBuf));
            return false;
        }
        x25519_basepoint(c_pub, c_priv);

        if (x25519_scalarmult(shared_secret, c_priv, s_pub) < 0) {
            crypto_wipe(c_priv, sizeof(c_priv));
            crypto_wipe(shared_secret, sizeof(shared_secret));
            crypto_wipe(pskBuf, sizeof(pskBuf));
            return false;
        }
        crypto_wipe(c_priv, sizeof(c_priv));

        sha256_ctx_t hctx;
        uint8_t clientResponse[X25519_KEY_SIZE + 32];
        memcpy(clientResponse, c_pub, X25519_KEY_SIZE);

        sha256_init(&hctx);
        sha256_update(&hctx, shared_secret, X25519_KEY_SIZE);
        sha256_update(&hctx, s_pub, X25519_KEY_SIZE);
        sha256_update(&hctx, c_pub, X25519_KEY_SIZE);
        sha256_update(&hctx, (const uint8_t *)pskBuf, pskLen);
        sha256_update(&hctx, (const uint8_t *)"CLIENT", 6);
        sha256_final(&hctx, clientResponse + X25519_KEY_SIZE);

        if (send_all(sock, clientResponse, sizeof(clientResponse)) < 0) {
            crypto_wipe(clientResponse, sizeof(clientResponse));
            crypto_wipe(shared_secret, sizeof(shared_secret));
            crypto_wipe(pskBuf, sizeof(pskBuf));
            return false;
        }
        crypto_wipe(clientResponse, sizeof(clientResponse));

        uint8_t recvServerDigest[32];
        uint8_t expectedServerDigest[32];
        if (recv_all(sock, recvServerDigest, 32) < 0) {
            crypto_wipe(shared_secret, sizeof(shared_secret));
            crypto_wipe(pskBuf, sizeof(pskBuf));
            return false;
        }

        sha256_init(&hctx);
        sha256_update(&hctx, shared_secret, X25519_KEY_SIZE);
        sha256_update(&hctx, s_pub, X25519_KEY_SIZE);
        sha256_update(&hctx, c_pub, X25519_KEY_SIZE);
        sha256_update(&hctx, (const uint8_t *)pskBuf, pskLen);
        sha256_update(&hctx, (const uint8_t *)"SERVER", 6);
        sha256_final(&hctx, expectedServerDigest);

        if (crypto_verify_32(recvServerDigest, expectedServerDigest) != 0) {
            crypto_wipe(expectedServerDigest, sizeof(expectedServerDigest));
            crypto_wipe(shared_secret, sizeof(shared_secret));
            crypto_wipe(pskBuf, sizeof(pskBuf));
            return false;
        }
        crypto_wipe(expectedServerDigest, sizeof(expectedServerDigest));

        sha256_stream_init(tx, shared_secret, s_pub, c_pub, pskBuf, STREAM_DIR_C2S);
        sha256_stream_init(rx, shared_secret, s_pub, c_pub, pskBuf, STREAM_DIR_S2C);
        crypto_wipe(shared_secret, sizeof(shared_secret));
        crypto_wipe(pskBuf, sizeof(pskBuf));
        return true;
    }

    bool OCR_TestServerConnection(std::string &out_msg)
    {
        char pskBuf[OCR_PSK_MAX_LEN];
        size_t pskLen = OCR_LoadPskFromSd(pskBuf, sizeof(pskBuf));
        if (pskLen == 0) {
            out_msg = "Error: /luma/ocr_psk.txt is missing on SD card!\nScan server QR code with [Start] or camera.";
            return false;
        }
        crypto_wipe(pskBuf, sizeof(pskBuf));

        std::string diag;
        int sock = OCR_ConnectServer(&diag);
        if (sock < 0) {
            out_msg = "Failed to connect to OCR Server!\n\n" + diag;
            return false;
        }

        u64 handshakeStart = svcGetSystemTick();
        sha256_stream_t tx, rx;
        bool ok = OCR_PerformHandshake(sock, &tx, &rx);
        u64 elapsedMs = (svcGetSystemTick() - handshakeStart) / 268123ULL;

        closesocket(sock);
        crypto_wipe(&tx, sizeof(tx));
        crypto_wipe(&rx, sizeof(rx));

        if (!ok) {
            out_msg = "Connected to " + s_lastConnectedEndpoint + ", but PSK authentication failed!\nCheck /luma/ocr_psk.txt or scan QR code.";
            return false;
        }

        out_msg = "Success! Secure connection established.\nEndpoint: " + s_lastConnectedEndpoint +
                  "\nRound-trip latency: " + std::to_string(elapsedMs) + " ms\n\n" + diag;
        return true;
    }

    // Capture screen pixels safely via Screen::ReadPixel
    static void CaptureScreen(const Screen &screen, u32 width, u32 height, u8 *out_rgb)
    {
        for (u32 y = 0; y < height; ++y) {
            for (u32 x = 0; x < width; ++x) {
                Color c;
                screen.ReadPixel(x, y, c);
                size_t idx = (y * width + x) * 3;
                out_rgb[idx + 0] = c.r;
                out_rgb[idx + 1] = c.g;
                out_rgb[idx + 2] = c.b;
            }
        }
    }

    static bool CaptureScreenToFile(const Screen &screen, u32 width, u32 height, File &fp)
    {
        if (!fp.IsOpen() || width > TOP_WIDTH) return false;
        if (fp.Seek(0, File::SET) != File::SUCCESS) return false;
        u8 rowBuf[TOP_WIDTH * 3];
        for (u32 y = 0; y < height; ++y) {
            for (u32 x = 0; x < width; ++x) {
                Color c;
                screen.ReadPixel(x, y, c);
                size_t idx = x * 3;
                rowBuf[idx + 0] = c.r;
                rowBuf[idx + 1] = c.g;
                rowBuf[idx + 2] = c.b;
            }
            if (fp.Write(rowBuf, (size_t)width * 3) != File::SUCCESS) return false;
        }
        fp.Flush();
        return true;
    }

    // Restore a rectangular region from saved pristine game framebuffer (or SD snapshot if screen_rgb == nullptr)
    static void RestoreRect(const Screen &screen, int rx, int ry, int rw, int rh, const u8 *screen_rgb, int screenW, int screenH)
    {
        if (!screen_rgb) {
            int scrIdx = (screenW == TOP_WIDTH) ? 0 : 1;
            File &fp = s_sdSnapFile[scrIdx];
            if (!fp.IsOpen()) return;
            int x0 = std::max(0, rx);
            int x1 = std::min(screenW, rx + rw);
            int y0 = std::max(0, ry);
            int y1 = std::min(screenH, ry + rh);
            if (x0 >= x1 || y0 >= y1) return;
            int spanW = x1 - x0;
            u8 rowBuf[TOP_WIDTH * 3];
            for (int y = y0; y < y1; ++y) {
                s64 off = ((s64)y * screenW + x0) * 3;
                if (fp.Seek(off, File::SET) != File::SUCCESS) break;
                if (fp.Read(rowBuf, (size_t)spanW * 3) != File::SUCCESS) break;
                for (int dx = 0; dx < spanW; ++dx) {
                    size_t idx = (size_t)dx * 3;
                    screen.DrawPixel(x0 + dx, y, Color(rowBuf[idx], rowBuf[idx + 1], rowBuf[idx + 2]));
                }
            }
            return;
        }
        for (int dy = 0; dy < rh; ++dy) {
            int y = ry + dy;
            if (y < 0 || y >= screenH) continue;
            for (int dx = 0; dx < rw; ++dx) {
                int x = rx + dx;
                if (x < 0 || x >= screenW) continue;
                size_t idx = (y * screenW + x) * 3;
                screen.DrawPixel(x, y, Color(screen_rgb[idx], screen_rgb[idx+1], screen_rgb[idx+2]));
            }
        }
    }

    static Color GetCleanPixelColor(int screenId, int x, int y, bool hasPopup, int popupTargetScreen, bool hasKanji = false, int kanjiTargetScreen = 0)
    {
        int screenW = (screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
        if (x < 0 || x >= screenW || y < 0 || y >= 240) return Color::Black;

        if (hasKanji && kanjiTargetScreen == screenId && s_kanji_tall) {
            int xOffset = (screenId == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;
            if (x >= xOffset && x < xOffset + POPUP_WIDTH && y >= 0 && y < POPUP_HEIGHT) {
                int px = x - xOffset;
                int py;
                if (y < 32) {
                    py = y;
                } else if (y >= 216) {
                    py = (KANJI_TALL_HEIGHT - 24) + (y - 216);
                } else {
                    py = y + std::max(0, std::min(s_kanjiScrollY, s_kanjiMaxScrollY));
                }
                size_t idx = (py * POPUP_WIDTH + px) * 3;
                return Color(s_kanji_tall[idx], s_kanji_tall[idx + 1], s_kanji_tall[idx + 2]);
            }
        }

        if (hasPopup && popupTargetScreen == screenId && s_popup_rgb) {
            int xOffset = (screenId == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;
            if (x >= xOffset && x < xOffset + POPUP_WIDTH && y >= 0 && y < POPUP_HEIGHT) {
                int px = x - xOffset;
                int py = y;
                size_t idx = (py * POPUP_WIDTH + px) * 3;
                return Color(s_popup_rgb[idx], s_popup_rgb[idx + 1], s_popup_rgb[idx + 2]);
            }
        }

        const u8 *bg = (screenId == SCREEN_ID_TOP) ? s_top_rgb : s_bot_rgb;
        if (!bg) return Color::Black;
        size_t idx = (y * screenW + x) * 3;
        return Color(bg[idx], bg[idx + 1], bg[idx + 2]);
    }

    static void RestorePixelUnder(int screenId, int x, int y, bool hasPopup, int popupTargetScreen, bool hasKanji = false, int kanjiTargetScreen = 0)
    {
        int screenW = (screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
        if (x < 0 || x >= screenW || y < 0 || y >= 240) return;
        const Screen &screen = (screenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        screen.DrawPixel(x, y, GetCleanPixelColor(screenId, x, y, hasPopup, popupTargetScreen, hasKanji, kanjiTargetScreen));
    }

    struct FuriganaItem {
        int x1;
        int x2;
        int y1;
        int y2;
        std::string kana;
    };

    static void DrawFuriganaOverlay(int screenId, const std::vector<FuriganaItem> &items)
    {
        if (items.empty()) return;
        const Screen &screen = (screenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        const int scrW = (screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
        const int scrH = 240;

        struct PlacedPill { int x1, y1, x2, y2; };
        std::vector<PlacedPill> placed;
        placed.reserve(items.size());

        const Color bgCol(14, 20, 32);
        const Color borderCol(50, 75, 110);

        for (const FuriganaItem &it : items) {
            if (it.kana.empty()) continue;
            int textW = FuriganaFont::MeasureFuriganaWidth(it.kana);
            if (textW <= 0) continue;
            int pillW = textW + 4;
            int pillH = 10;
            int centerX = (it.x1 + it.x2) / 2;
            int px = centerX - pillW / 2;
            int py = it.y1 - pillH - 1;
            if (py < 1) py = std::min(scrH - pillH - 1, it.y2 + 1);
            px = std::max(1, std::min(px, scrW - pillW - 1));

            // Simple horizontal nudge if overlapping an already-placed pill on the same row
            for (const PlacedPill &pl : placed) {
                if (py < pl.y2 && py + pillH > pl.y1 && px < pl.x2 + 1 && px + pillW + 1 > pl.x1) {
                    int shifted = pl.x2 + 2;
                    if (shifted + pillW <= scrW - 1) px = shifted;
                }
            }
            placed.push_back({px, py, px + pillW, py + pillH});

            screen.DrawRect(px, py, pillW, pillH, bgCol, true);
            screen.DrawRect(px, py, pillW, pillH, borderCol, false);

            int gx = px + 2;
            int gyBase = py + 1;
            size_t idx = 0;
            while (idx < it.kana.size()) {
                uint8_t c0 = (uint8_t)it.kana[idx];
                uint32_t cp = 0;
                if (c0 < 0x80) { cp = c0; idx += 1; }
                else if ((c0 & 0xE0) == 0xC0 && idx + 1 < it.kana.size()) {
                    cp = ((uint32_t)(c0 & 0x1F) << 6) | ((uint8_t)it.kana[idx + 1] & 0x3F);
                    idx += 2;
                } else if ((c0 & 0xF0) == 0xE0 && idx + 2 < it.kana.size()) {
                    cp = ((uint32_t)(c0 & 0x0F) << 12) | (((uint8_t)it.kana[idx + 1] & 0x3F) << 6) | ((uint8_t)it.kana[idx + 2] & 0x3F);
                    idx += 3;
                } else if ((c0 & 0xF8) == 0xF0 && idx + 3 < it.kana.size()) {
                    cp = ((uint32_t)(c0 & 0x07) << 18) | (((uint8_t)it.kana[idx + 1] & 0x3F) << 12) | (((uint8_t)it.kana[idx + 2] & 0x3F) << 6) | ((uint8_t)it.kana[idx + 3] & 0x3F);
                    idx += 4;
                } else { idx += 1; continue; }

                const FuriganaFont::FuriganaGlyph *g = FuriganaFont::FindFuriganaGlyph(cp);
                if (!g) { gx += 6; continue; }
                const uint8_t *src = FuriganaFont::kFuriganaBitmapData + g->dataOff;
                int p = 0;
                for (int row = 0; row < (int)g->h; ++row) {
                    int dy = gyBase + row + (8 - (int)g->h) / 2;
                    if (dy < py + 1 || dy >= py + pillH - 1) { p += (int)g->w; continue; }
                    for (int col = 0; col < (int)g->w; ++col) {
                        int dx = gx + col;
                        uint8_t packedByte = src[p >> 1];
                        uint8_t a4 = (p & 1) ? (packedByte & 0x0F) : (packedByte >> 4);
                        ++p;
                        if (a4 == 0 || dx < px + 1 || dx >= px + pillW - 1) continue;
                        uint8_t cr = (uint8_t)(bgCol.r + ((245 - bgCol.r) * a4) / 15);
                        uint8_t cg = (uint8_t)(bgCol.g + ((242 - bgCol.g) * a4) / 15);
                        uint8_t cb = (uint8_t)(bgCol.b + ((220 - bgCol.b) * a4) / 15);
                        screen.DrawPixel(dx, dy, Color(cr, cg, cb));
                    }
                }
                gx += (int)g->adv;
            }
        }
    }

    // Cursor Drawing & Restoration
    static void SaveCursorBg(int screenId, int x, int y, u8 *outRgb)
    {
        const Screen &screen = (screenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        int screenW = (screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
        size_t p = 0;
        for (int dy = -CURSOR_HALF; dy <= CURSOR_HALF; ++dy) {
            int py = y + dy;
            for (int dx = -CURSOR_HALF; dx <= CURSOR_HALF; ++dx) {
                int px = x + dx;
                Color c = Color::Black;
                if (py >= 0 && py < 240 && px >= 0 && px < screenW) {
                    screen.ReadPixel(px, py, c);
                }
                outRgb[p++] = c.r;
                outRgb[p++] = c.g;
                outRgb[p++] = c.b;
            }
        }
    }

    static void RestoreCursorBg(int screenId, int x, int y, const u8 *savedRgb)
    {
        const Screen &screen = (screenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        int screenW = (screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
        size_t p = 0;
        for (int dy = -CURSOR_HALF; dy <= CURSOR_HALF; ++dy) {
            int py = y + dy;
            for (int dx = -CURSOR_HALF; dx <= CURSOR_HALF; ++dx) {
                int px = x + dx;
                if (py >= 0 && py < 240 && px >= 0 && px < screenW) {
                    screen.DrawPixel(px, py, Color(savedRgb[p], savedRgb[p + 1], savedRgb[p + 2]));
                }
                p += 3;
            }
        }
    }

    static void RestoreCursorArea(int screenId, int x, int y, bool hasPopup, int popupTargetScreen, bool hasKanji = false, int kanjiTargetScreen = 0)
    {
        for (int dy = -CURSOR_HALF; dy <= CURSOR_HALF; ++dy) {
            int py = y + dy;
            if (py < 0 || py >= 240) continue;
            for (int dx = -CURSOR_HALF; dx <= CURSOR_HALF; ++dx) {
                int px = x + dx;
                RestorePixelUnder(screenId, px, py, hasPopup, popupTargetScreen, hasKanji, kanjiTargetScreen);
            }
        }
    }

    static void DrawCursor(int screenId, int x, int y, bool translateMode, bool selectingBox)
    {
        const Screen &screen = (screenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        int screenW = (screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
        Color fg = translateMode ? (selectingBox ? Color(255, 220, 0) : Color(0, 229, 255)) : Color(255, 32, 32);
        Color black = Color::Black;

        for (int dy = -CURSOR_HALF; dy <= CURSOR_HALF; ++dy) {
            int py = y + dy;
            if (py < 0 || py >= 240) continue;
            for (int dx = -CURSOR_HALF; dx <= CURSOR_HALF; ++dx) {
                int px = x + dx;
                if (px < 0 || px >= screenW) continue;
                if (dx == 0 || dy == 0) {
                    screen.DrawPixel(px, py, fg);
                } else if (abs(dx) == 1 || abs(dy) == 1) {
                    screen.DrawPixel(px, py, black);
                }
            }
        }
    }

    // Selection Box Drawing & Restoration
    struct SelBoxState {
        int  screenId{0};
        int  x1{0}, y1{0};
        int  x2{0}, y2{0};
        int  drawn_rx1{0}, drawn_ry1{0};
        int  drawn_w{0}, drawn_h{0};
        bool active{false};
        bool is_drawn{false};
    };

    static void RestoreSelBoxArea(const SelBoxState &sb, bool hasPopup, int popupTargetScreen, bool hasKanji = false, int kanjiTargetScreen = 0)
    {
        if (!sb.is_drawn) return;
        int rx1 = sb.drawn_rx1;
        int ry1 = sb.drawn_ry1;
        int rx2 = rx1 + sb.drawn_w - 1;
        int ry2 = ry1 + sb.drawn_h - 1;

        const u8 *scrRgb = (sb.screenId == SCREEN_ID_TOP) ? s_top_rgb : s_bot_rgb;
        if (!scrRgb &&
            !(hasPopup && popupTargetScreen == sb.screenId && s_popup_rgb) &&
            !(hasKanji && kanjiTargetScreen == sb.screenId && s_kanji_tall)) {
            const Screen &scr = (sb.screenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
            int scrW = (sb.screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
            int w = rx2 - rx1 + 1;
            int h = ry2 - ry1 + 1;
            RestoreRect(scr, rx1, ry1, w, std::min(2, h), nullptr, scrW, 240);
            if (h > 2) RestoreRect(scr, rx1, std::max(ry1 + 2, ry2 - 1), w, std::min(2, h - 2), nullptr, scrW, 240);
            if (h > 4) {
                RestoreRect(scr, rx1, ry1 + 2, std::min(2, w), h - 4, nullptr, scrW, 240);
                if (w > 2) RestoreRect(scr, std::max(rx1 + 2, rx2 - 1), ry1 + 2, std::min(2, w - 2), h - 4, nullptr, scrW, 240);
            }
            return;
        }

        for (int y = ry1; y <= ry2; ++y) {
            for (int x = rx1; x <= rx2; ++x) {
                bool isOuter = (x == rx1 || x == rx2 || y == ry1 || y == ry2);
                bool isInner = (x == rx1 + 1 || x == rx2 - 1 || y == ry1 + 1 || y == ry2 - 1);
                if (isOuter || isInner) {
                    RestorePixelUnder(sb.screenId, x, y, hasPopup, popupTargetScreen, hasKanji, kanjiTargetScreen);
                }
            }
        }
    }

    static void DrawSelBox(SelBoxState &sb)
    {
        if (!sb.active) return;
        const Screen &screen = (sb.screenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        int screenW = (sb.screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;

        int rx1 = std::min(sb.x1, sb.x2);
        int rx2 = std::max(sb.x1, sb.x2);
        int ry1 = std::min(sb.y1, sb.y2);
        int ry2 = std::max(sb.y1, sb.y2);

        rx1 = std::max(0, std::min(rx1, screenW - 1));
        rx2 = std::max(0, std::min(rx2, screenW - 1));
        ry1 = std::max(0, std::min(ry1, 239));
        ry2 = std::max(0, std::min(ry2, 239));

        int w = rx2 - rx1 + 1;
        int h = ry2 - ry1 + 1;
        sb.drawn_rx1 = rx1;
        sb.drawn_ry1 = ry1;
        sb.drawn_w = w;
        sb.drawn_h = h;

        for (int y = ry1; y <= ry2; ++y) {
            for (int x = rx1; x <= rx2; ++x) {
                bool isOuter = (x == rx1 || x == rx2 || y == ry1 || y == ry2);
                bool isInner = (x == rx1 + 1 || x == rx2 - 1 || y == ry1 + 1 || y == ry2 - 1);
                if (isOuter) {
                    Color c = (((x + y) & 4) == 0) ? Color(0, 240, 255) : Color(255, 232, 48);
                    screen.DrawPixel(x, y, c);
                } else if (isInner) {
                    screen.DrawPixel(x, y, Color(16, 22, 36));
                }
            }
        }
        sb.is_drawn = true;
    }

    static void DrawPopupImage(int targetScreenId, const u8 *popupRgb)
    {
        const Screen &screen = (targetScreenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        int xOffset = (targetScreenId == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;
        for (int y = 0; y < POPUP_HEIGHT; ++y) {
            for (int x = 0; x < POPUP_WIDTH; ++x) {
                size_t idx = (y * POPUP_WIDTH + x) * 3;
                screen.DrawPixel(x + xOffset, y, Color(popupRgb[idx], popupRgb[idx+1], popupRgb[idx+2]));
            }
        }
    }

    // Draw a 240px-high crop of the tall kanji buffer starting at scrollY,
    // then overlay fixed UI elements (border, footer bar) that must not scroll.
    // Draw a 240px-high kanji window:
    //   - Screen y=0..31:   pinned header (from tall canvas y=0..31)
    //   - Screen y=32..215: scrollable content (from tall canvas y = y + scrollY)
    //   - Screen y=216..239: pinned footer (from tall canvas y=376..399)
    //   - Outer border (2px light-blue) + header/footer divider lines overlaid
    static void DrawKanjiCrop(int targetScreenId, const u8 *tallRgb, int scrollY)
    {
        static const int HEADER_HEIGHT   = 32;                     // pinned header rows
        static const int FOOTER_SCREEN_Y = 216;                    // screen y where footer starts
        static const int FOOTER_TALL_Y   = KANJI_TALL_HEIGHT - 24; // 376 — server-rendered footer

        scrollY = std::max(0, std::min(scrollY, s_kanjiMaxScrollY));
        const Screen &screen = (targetScreenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        int xOffset = (targetScreenId == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;

        // 1. Pinned header (screen y = 0..31, source: tall y = 0..31)
        for (int y = 0; y < HEADER_HEIGHT; ++y) {
            for (int x = 0; x < POPUP_WIDTH; ++x) {
                size_t idx = (y * POPUP_WIDTH + x) * 3;
                screen.DrawPixel(x + xOffset, y, Color(tallRgb[idx], tallRgb[idx+1], tallRgb[idx+2]));
            }
        }

        // 2. Scrollable content (screen y = 32..215, source: tall y = y + scrollY)
        for (int y = HEADER_HEIGHT; y < FOOTER_SCREEN_Y; ++y) {
            int tallY = y + scrollY;
            for (int x = 0; x < POPUP_WIDTH; ++x) {
                size_t idx = (tallY * POPUP_WIDTH + x) * 3;
                screen.DrawPixel(x + xOffset, y, Color(tallRgb[idx], tallRgb[idx+1], tallRgb[idx+2]));
            }
        }

        // 3. Pinned footer (screen y = 216..239, source: tall y = 376..399)
        for (int y = FOOTER_SCREEN_Y; y < POPUP_HEIGHT; ++y) {
            int tallY = FOOTER_TALL_Y + (y - FOOTER_SCREEN_Y);
            for (int x = 0; x < POPUP_WIDTH; ++x) {
                size_t idx = (tallY * POPUP_WIDTH + x) * 3;
                screen.DrawPixel(x + xOffset, y, Color(tallRgb[idx], tallRgb[idx+1], tallRgb[idx+2]));
            }
        }

        // 4. Fixed border overlay (2px light-blue)
        Color borderCol(88, 166, 255);
        // Top edge
        for (int x = 0; x < POPUP_WIDTH; ++x) {
            screen.DrawPixel(x + xOffset, 0, borderCol);
            screen.DrawPixel(x + xOffset, 1, borderCol);
        }
        // Bottom edge
        for (int x = 0; x < POPUP_WIDTH; ++x) {
            screen.DrawPixel(x + xOffset, POPUP_HEIGHT - 2, borderCol);
            screen.DrawPixel(x + xOffset, POPUP_HEIGHT - 1, borderCol);
        }
        // Left and right edges
        for (int y = 0; y < POPUP_HEIGHT; ++y) {
            screen.DrawPixel(0 + xOffset, y, borderCol);
            screen.DrawPixel(1 + xOffset, y, borderCol);
            screen.DrawPixel(POPUP_WIDTH - 2 + xOffset, y, borderCol);
            screen.DrawPixel(POPUP_WIDTH - 1 + xOffset, y, borderCol);
        }
        // Header separator line (screen y=31)
        for (int x = 2; x < POPUP_WIDTH - 2; ++x) {
            screen.DrawPixel(x + xOffset, HEADER_HEIGHT - 1, borderCol);
        }
        // Footer separator line (screen y=216)
        for (int x = 2; x < POPUP_WIDTH - 2; ++x) {
            screen.DrawPixel(x + xOffset, FOOTER_SCREEN_Y, borderCol);
        }
    }

    // =========================================================================
    // Client-Side Popup Bundle Parsing & 4-bpp Glyph Rendering
    // =========================================================================

    static const int GLOSS_VISIBLE_LINES = 7;
    static const int POS_WINDOW_CHARS = 36;

    struct PopupGlyph {
        uint8_t width{0};
        uint8_t height{0};
        int8_t  offsetX{0};
        int8_t  offsetY{0};
        uint8_t advanceX{0};
        std::vector<uint8_t> packed;
    };

    struct PopupEntry {
        std::string matchedSurface;
        std::string contextText;
        std::string headword;
        std::string reading;
        std::string pos;
        bool found{false};
        bool ocrDisagreement{false};
        std::string ocrBadge;
        std::string rankJlpt;
        std::vector<std::string> wrappedLines;
    };

    struct PopupVariant {
        std::string enginesLabel;
        std::string ocrText;
        std::vector<PopupEntry> entries;
    };

    using GlyphMap = std::unordered_map<uint64_t, PopupGlyph>;

    struct PopupBundle {
        bool active{false};
        bool fromScreenBundle{false};
        size_t cachedSpotIdx{0};
        uint8_t sourceScreenId{0};
        uint16_t x{0};
        uint16_t y{0};
        std::string footerLookup{"A"};
        std::string footerMode{"SEL"};
        std::string footerAnki{"X"};
        std::string statusBanner;
        uint8_t statusLevel{0};
        GlyphMap glyphs;
        std::vector<PopupVariant> variants;
        size_t curVariantIdx{0};
        size_t curEntryIdx{0};
        int glossScrollY{0};
        int posScrollX{0};
    };

    struct ScreenSpotMeta {
        int16_t x1{0}, y1{0}, x2{0}, y2{0};
        uint32_t spotOff{0};
        bool hasVariants{false};
    };

    struct ScreenParagraph {
        int16_t x1{0}, y1{0}, x2{0}, y2{0};
        uint16_t firstSpotIdx{0}, lastSpotIdx{0};
    };

    struct ScreenBundle {
        bool ready{false};
        uint8_t sourceScreenId{0};
        SessionBuffer rawBuf;
        size_t rawLen{0};
        std::string footerLookup{"A"};
        std::string footerMode{"SEL"};
        std::string footerAnki{"X"};
        size_t glyphsOff{0};
        std::vector<uint32_t> ctxOffs;
        std::vector<uint32_t> entryOffs;
        std::vector<ScreenSpotMeta> spots;
        std::vector<ScreenParagraph> paragraphs;
    };

    static inline uint64_t GlyphKey(uint8_t fontId, uint32_t cp)
    {
        return ((uint64_t)fontId << 32) | (uint64_t)cp;
    }

    static std::vector<uint32_t> Utf8ToCodepoints(const std::string &s)
    {
        std::vector<uint32_t> cps;
        size_t i = 0;
        const size_t n = s.size();
        while (i < n) {
            uint8_t c = (uint8_t)s[i];
            if (c < 0x80) {
                cps.push_back(c);
                ++i;
            } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
                cps.push_back(((uint32_t)(c & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F));
                i += 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
                cps.push_back(((uint32_t)(c & 0x0F) << 12) | (((uint8_t)s[i + 1] & 0x3F) << 6) | ((uint8_t)s[i + 2] & 0x3F));
                i += 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
                cps.push_back(((uint32_t)(c & 0x07) << 18) | (((uint8_t)s[i + 1] & 0x3F) << 12) | (((uint8_t)s[i + 2] & 0x3F) << 6) | ((uint8_t)s[i + 3] & 0x3F));
                i += 4;
            } else {
                cps.push_back('?');
                ++i;
            }
        }
        return cps;
    }

    static std::string CodepointsToUtf8(const std::vector<uint32_t> &cps, size_t start, size_t count)
    {
        std::string out;
        size_t end = std::min(cps.size(), start + count);
        for (size_t i = start; i < end; ++i) {
            uint32_t cp = cps[i];
            if (cp < 0x80) {
                out.push_back((char)cp);
            } else if (cp < 0x800) {
                out.push_back((char)(0xC0 | (cp >> 6)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back((char)(0xE0 | (cp >> 12)));
                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            } else {
                out.push_back((char)(0xF0 | (cp >> 18)));
                out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            }
        }
        return out;
    }

    static bool ReadU8(const uint8_t *buf, size_t len, size_t &off, uint8_t &out)
    {
        if (off + 1 > len) return false;
        out = buf[off++];
        return true;
    }

    static bool ReadU16(const uint8_t *buf, size_t len, size_t &off, uint16_t &out)
    {
        if (off + 2 > len) return false;
        out = (uint16_t)buf[off] | ((uint16_t)buf[off + 1] << 8);
        off += 2;
        return true;
    }

    static bool ReadI16(const uint8_t *buf, size_t len, size_t &off, int16_t &out)
    {
        uint16_t v = 0;
        if (!ReadU16(buf, len, off, v)) return false;
        out = (int16_t)v;
        return true;
    }

    static bool ReadU32(const uint8_t *buf, size_t len, size_t &off, uint32_t &out)
    {
        if (off + 4 > len) return false;
        out = (uint32_t)buf[off] | ((uint32_t)buf[off + 1] << 8) | ((uint32_t)buf[off + 2] << 16) | ((uint32_t)buf[off + 3] << 24);
        off += 4;
        return true;
    }

    static bool ReadStrU8(const uint8_t *buf, size_t len, size_t &off, std::string &out)
    {
        uint8_t n = 0;
        if (!ReadU8(buf, len, off, n) || off + n > len) return false;
        out.assign((const char *)(buf + off), n);
        off += n;
        return true;
    }

    static bool ReadStrU16(const uint8_t *buf, size_t len, size_t &off, std::string &out)
    {
        uint16_t n = 0;
        if (!ReadU16(buf, len, off, n) || off + n > len) return false;
        out.assign((const char *)(buf + off), n);
        off += n;
        return true;
    }

    static bool ParsePopupGlyphs(const uint8_t *buf, size_t len, size_t &off, std::unordered_map<uint64_t, PopupGlyph> &glyphs)
    {
        uint16_t count = 0;
        if (!ReadU16(buf, len, off, count)) return false;
        if (count > 4096 || !HeapCanFit(std::min<size_t>((size_t)count * 24, 32768) + 16384)) return false;
        for (uint16_t i = 0; i < count; ++i) {
            uint32_t cp = 0;
            uint8_t fid = 0, gw = 0, gh = 0, adv = 0;
            uint8_t oxRaw = 0, oyRaw = 0;
            if (!ReadU32(buf, len, off, cp) || !ReadU8(buf, len, off, fid) ||
                !ReadU8(buf, len, off, gw) || !ReadU8(buf, len, off, gh) ||
                !ReadU8(buf, len, off, oxRaw) || !ReadU8(buf, len, off, oyRaw) ||
                !ReadU8(buf, len, off, adv)) {
                return false;
            }
            size_t packedBytes = ((size_t)gw * (size_t)gh + 1) / 2;
            if (off + packedBytes > len) return false;
            PopupGlyph g;
            g.width = gw;
            g.height = gh;
            g.offsetX = (int8_t)oxRaw;
            g.offsetY = (int8_t)oyRaw;
            g.advanceX = adv;
            if (packedBytes > 0) {
                g.packed.assign(buf + off, buf + off + packedBytes);
            }
            off += packedBytes;
            glyphs[GlyphKey(fid, cp)] = std::move(g);
        }
        return true;
    }

    static uint8_t ClassifyStatusBanner(const std::string &banner)
    {
        if (banner.compare(0, 10, "Anki Error") == 0 || banner.compare(0, 11, "Set AnkiWeb") == 0) return 2;
        if (banner.compare(0, 7, "Adding ") == 0 || banner.compare(0, 12, "Translating ") == 0) return 1;
        return 0;
    }

    static bool ParseEntryFields(const uint8_t *buf, size_t len, size_t &off, PopupEntry &e, bool hasCtxIdx, const std::vector<uint32_t> *ctxOffs)
    {
        uint8_t fFlag = 0, dFlag = 0;
        uint16_t numLines = 0;
        if (!ReadStrU16(buf, len, off, e.matchedSurface)) return false;
        if (hasCtxIdx) {
            uint16_t cIdx = 0;
            if (!ReadU16(buf, len, off, cIdx)) return false;
            if (ctxOffs && cIdx < ctxOffs->size()) {
                size_t co = (*ctxOffs)[cIdx];
                if (!ReadStrU16(buf, len, co, e.contextText)) return false;
            }
        } else {
            if (!ReadStrU16(buf, len, off, e.contextText)) return false;
        }
        if (!ReadStrU16(buf, len, off, e.headword) ||
            !ReadStrU16(buf, len, off, e.reading) ||
            !ReadStrU16(buf, len, off, e.pos) ||
            !ReadU8(buf, len, off, fFlag) ||
            !ReadU8(buf, len, off, dFlag) ||
            !ReadStrU8(buf, len, off, e.ocrBadge) ||
            !ReadStrU8(buf, len, off, e.rankJlpt) ||
            !ReadU16(buf, len, off, numLines)) {
            return false;
        }
        e.found = (fFlag != 0);
        e.ocrDisagreement = (dFlag != 0);
        if (numLines > 2048 || (size_t)numLines * 2 > len - off) return false;
        e.wrappedLines.reserve(numLines);
        for (uint16_t li = 0; li < numLines; ++li) {
            std::string ln;
            if (!ReadStrU16(buf, len, off, ln)) return false;
            e.wrappedLines.push_back(std::move(ln));
        }
        return true;
    }

    static bool ParsePopupBundle(const uint8_t *buf, size_t len, PopupBundle &out)
    {
        PopupBundle b;
        size_t off = 0;
        if (!ReadU8(buf, len, off, b.sourceScreenId) ||
            !ReadU16(buf, len, off, b.x) ||
            !ReadU16(buf, len, off, b.y) ||
            !ReadStrU8(buf, len, off, b.footerLookup) ||
            !ReadStrU8(buf, len, off, b.footerMode) ||
            !ReadStrU8(buf, len, off, b.footerAnki) ||
            !ReadStrU8(buf, len, off, b.statusBanner)) {
            return false;
        }
        b.statusLevel = ClassifyStatusBanner(b.statusBanner);
        if (!ParsePopupGlyphs(buf, len, off, b.glyphs)) return false;

        uint8_t numVars = 0;
        if (!ReadU8(buf, len, off, numVars)) return false;
        b.variants.reserve(numVars);
        for (uint8_t vi = 0; vi < numVars; ++vi) {
            PopupVariant v;
            uint16_t numEntries = 0;
            if (!ReadStrU8(buf, len, off, v.enginesLabel) ||
                !ReadStrU16(buf, len, off, v.ocrText) ||
                !ReadU16(buf, len, off, numEntries)) {
                return false;
            }
            if (numEntries > 2048 || (size_t)numEntries * 10 > len - off) return false;
            v.entries.reserve(numEntries);
            for (uint16_t ei = 0; ei < numEntries; ++ei) {
                PopupEntry e;
                if (!ParseEntryFields(buf, len, off, e, false, nullptr)) return false;
                v.entries.push_back(std::move(e));
            }
            if (!v.entries.empty()) {
                b.variants.push_back(std::move(v));
            }
        }
        if (b.variants.empty()) return false;
        b.active = true;
        out = std::move(b);
        return true;
    }

    static bool ParseScreenBundle(SessionBuffer &rawSb, size_t len, ScreenBundle &out,
                                  int *outFailStep = nullptr, uint32_t *outRawLen = nullptr)
    {
        auto fail = [&](int step) -> bool {
            if (outFailStep) *outFailStep = step;
            return false;
        };
        if (outFailStep) *outFailStep = 0;
        if (outRawLen) *outRawLen = 0;
        if (!rawSb.ptr) return fail(1);
        const uint8_t *buf = rawSb.ptr;
        size_t off = 0;
        uint8_t compFlag = 0;
        uint32_t rawLen = 0;
        if (!ReadU8(buf, len, off, compFlag) || !ReadU32(buf, len, off, rawLen)) return fail(2);
        if (outRawLen) *outRawLen = rawLen;
        if (rawLen == 0 || rawLen > 2 * 1024 * 1024) return fail(3);

        ScreenBundle b;
        if (!b.rawBuf.AllocSvcOnly(0x074A0000, rawLen, 0x07460000)) {
            if (!HeapCanFit(rawLen + 98304) || !b.rawBuf.Alloc(0x074A0000, rawLen, 0x07460000)) {
                return fail(4);
            }
        }
        size_t rLen = len - off;
        if (compFlag & 1) {
            uLongf destLen = (uLongf)rawLen;
            if (uncompress(b.rawBuf.ptr, &destLen, buf + off, (uLong)(len - off)) != Z_OK || destLen == 0) {
                return fail(5);
            }
            rLen = (size_t)destLen;
        } else {
            if (rLen < rawLen) return fail(6);
            memcpy(b.rawBuf.ptr, buf + off, rawLen);
            rLen = rawLen;
        }
        rawSb.Free();
        b.rawLen = rLen;

        const uint8_t *raw = b.rawBuf.ptr;
        size_t pOff = 0;
        if (!ReadU8(raw, rLen, pOff, b.sourceScreenId) ||
            !ReadStrU8(raw, rLen, pOff, b.footerLookup) ||
            !ReadStrU8(raw, rLen, pOff, b.footerMode) ||
            !ReadStrU8(raw, rLen, pOff, b.footerAnki)) {
            return fail(8);
        }

        auto skipStrU8 = [&](size_t &o) -> bool {
            uint8_t n = 0;
            if (!ReadU8(raw, rLen, o, n) || o + n > rLen) return false;
            o += n;
            return true;
        };
        auto skipStrU16 = [&](size_t &o) -> bool {
            uint16_t n = 0;
            if (!ReadU16(raw, rLen, o, n) || o + n > rLen) return false;
            o += n;
            return true;
        };

        b.glyphsOff = pOff;
        uint16_t glyphCount = 0;
        if (!ReadU16(raw, rLen, pOff, glyphCount) || glyphCount > 4096) return fail(9);
        for (uint16_t i = 0; i < glyphCount; ++i) {
            uint32_t cp = 0;
            uint8_t fid = 0, gw = 0, gh = 0, ox = 0, oy = 0, adv = 0;
            if (!ReadU32(raw, rLen, pOff, cp) || !ReadU8(raw, rLen, pOff, fid) ||
                !ReadU8(raw, rLen, pOff, gw) || !ReadU8(raw, rLen, pOff, gh) ||
                !ReadU8(raw, rLen, pOff, ox) || !ReadU8(raw, rLen, pOff, oy) ||
                !ReadU8(raw, rLen, pOff, adv)) {
                return fail(9);
            }
            size_t packedBytes = ((size_t)gw * (size_t)gh + 1) / 2;
            if (pOff + packedBytes > rLen) return fail(9);
            pOff += packedBytes;
        }

        uint16_t numCtx = 0;
        if (!ReadU16(raw, rLen, pOff, numCtx)) return fail(10);
        if (numCtx > 2048 || (size_t)numCtx * 2 > rLen - pOff) return fail(11);
        b.ctxOffs.reserve(numCtx);
        for (uint16_t i = 0; i < numCtx; ++i) {
            b.ctxOffs.push_back((uint32_t)pOff);
            if (!skipStrU16(pOff)) return fail(12);
        }

        uint16_t numEntries = 0;
        if (!ReadU16(raw, rLen, pOff, numEntries) || numEntries > 4096) return fail(13);
        b.entryOffs.reserve(numEntries);
        for (uint16_t i = 0; i < numEntries; ++i) {
            b.entryOffs.push_back((uint32_t)pOff);
            uint16_t cIdx = 0, numLines = 0;
            uint8_t fFlag = 0, dFlag = 0;
            if (!skipStrU16(pOff) || !ReadU16(raw, rLen, pOff, cIdx) ||
                !skipStrU16(pOff) || !skipStrU16(pOff) || !skipStrU16(pOff) ||
                !ReadU8(raw, rLen, pOff, fFlag) || !ReadU8(raw, rLen, pOff, dFlag) ||
                !skipStrU8(pOff) || !skipStrU8(pOff) || !ReadU16(raw, rLen, pOff, numLines)) {
                return fail(15);
            }
            if (numLines > 2048 || (size_t)numLines * 2 > rLen - pOff) return fail(15);
            for (uint16_t li = 0; li < numLines; ++li) {
                if (!skipStrU16(pOff)) return fail(15);
            }
        }

        uint16_t numSpots = 0;
        if (!ReadU16(raw, rLen, pOff, numSpots)) return fail(16);
        if (numSpots > 2048 || (size_t)numSpots * 9 > rLen - pOff) return fail(17);
        b.spots.resize(numSpots);
        for (uint16_t i = 0; i < numSpots; ++i) {
            ScreenSpotMeta &sp = b.spots[i];
            if (!ReadI16(raw, rLen, pOff, sp.x1) || !ReadI16(raw, rLen, pOff, sp.y1) ||
                !ReadI16(raw, rLen, pOff, sp.x2) || !ReadI16(raw, rLen, pOff, sp.y2)) {
                return fail(18);
            }
            sp.spotOff = (uint32_t)pOff;
            uint8_t numVars = 0;
            if (!ReadU8(raw, rLen, pOff, numVars)) return fail(18);
            sp.hasVariants = false;
            for (uint8_t vi = 0; vi < numVars; ++vi) {
                uint16_t nE = 0;
                if (!skipStrU8(pOff) || !skipStrU16(pOff) || !ReadU16(raw, rLen, pOff, nE)) {
                    return fail(19);
                }
                if (nE > 2048 || (size_t)nE * 2 > rLen - pOff) return fail(20);
                for (uint16_t k = 0; k < nE; ++k) {
                    uint16_t eIdx = 0;
                    if (!ReadU16(raw, rLen, pOff, eIdx) || eIdx >= b.entryOffs.size()) return fail(21);
                }
                if (nE > 0) sp.hasVariants = true;
            }
        }

        uint16_t numParas = 0;
        if (!ReadU16(raw, rLen, pOff, numParas)) return fail(22);
        if (numParas > 2048 || (size_t)numParas * 12 > rLen - pOff) return fail(23);
        b.paragraphs.reserve(numParas);
        for (uint16_t i = 0; i < numParas; ++i) {
            ScreenParagraph sp;
            if (!ReadI16(raw, rLen, pOff, sp.x1) || !ReadI16(raw, rLen, pOff, sp.y1) ||
                !ReadI16(raw, rLen, pOff, sp.x2) || !ReadI16(raw, rLen, pOff, sp.y2) ||
                !ReadU16(raw, rLen, pOff, sp.firstSpotIdx) || !ReadU16(raw, rLen, pOff, sp.lastSpotIdx)) {
                return false;
            }
            if (sp.firstSpotIdx < b.spots.size() && sp.lastSpotIdx < b.spots.size()) {
                b.paragraphs.push_back(sp);
            }
        }

        b.ready = true;
        out = std::move(b);
        return true;
    }

    static bool MaterializeSpotToPopupBundle(const ScreenBundle &sb, size_t spotIdx,
                                            uint16_t clickX, uint16_t clickY, PopupBundle &out)
    {
        out = PopupBundle();
        if (!sb.ready || !sb.rawBuf.ptr || spotIdx >= sb.spots.size()) return false;
        const uint8_t *raw = sb.rawBuf.ptr;
        const size_t rLen = sb.rawLen;
        size_t pOff = sb.spots[spotIdx].spotOff;

        uint8_t numVars = 0;
        if (!ReadU8(raw, rLen, pOff, numVars)) return false;

        std::vector<uint64_t> needed;
        needed.reserve(512);
        for (uint8_t fid = 0; fid <= 2; ++fid) {
            for (uint32_t cp = 0x20; cp <= 0x7E; ++cp) {
                needed.push_back(GlyphKey(fid, cp));
            }
            needed.push_back(GlyphKey(fid, 0x2026));
        }
        auto addStr = [&](uint8_t fid, const std::string &s) {
            for (uint32_t cp : Utf8ToCodepoints(s)) {
                if (cp > 0x7E) needed.push_back(GlyphKey(fid, cp));
            }
        };
        addStr(0, sb.footerLookup);
        addStr(0, sb.footerMode);
        addStr(0, sb.footerAnki);

        PopupBundle b;
        b.sourceScreenId = sb.sourceScreenId;
        b.x = clickX;
        b.y = clickY;
        b.footerLookup = sb.footerLookup;
        b.footerMode = sb.footerMode;
        b.footerAnki = sb.footerAnki;
        b.fromScreenBundle = true;
        b.cachedSpotIdx = spotIdx;
        b.variants.reserve(numVars);

        for (uint8_t vi = 0; vi < numVars; ++vi) {
            PopupVariant pv;
            uint16_t nE = 0;
            if (!ReadStrU8(raw, rLen, pOff, pv.enginesLabel) ||
                !ReadStrU16(raw, rLen, pOff, pv.ocrText) ||
                !ReadU16(raw, rLen, pOff, nE)) {
                return false;
            }
            addStr(0, pv.enginesLabel);
            addStr(0, pv.ocrText);
            pv.entries.reserve(nE);
            for (uint16_t k = 0; k < nE; ++k) {
                uint16_t eIdx = 0;
                if (!ReadU16(raw, rLen, pOff, eIdx) || eIdx >= sb.entryOffs.size()) return false;
                size_t eOff = sb.entryOffs[eIdx];
                PopupEntry e;
                if (!ParseEntryFields(raw, rLen, eOff, e, true, &sb.ctxOffs)) return false;
                addStr(0, e.matchedSurface);
                addStr(0, e.contextText);
                addStr(0, e.ocrBadge);
                addStr(0, e.rankJlpt);
                addStr(2, e.headword);
                addStr(2, e.reading);
                addStr(1, e.pos);
                for (const auto &ln : e.wrappedLines) addStr(1, ln);
                pv.entries.push_back(std::move(e));
            }
            if (!pv.entries.empty()) b.variants.push_back(std::move(pv));
        }
        if (b.variants.empty()) return false;

        std::sort(needed.begin(), needed.end());
        needed.erase(std::unique(needed.begin(), needed.end()), needed.end());

        size_t gOff = sb.glyphsOff;
        uint16_t gCount = 0;
        if (!ReadU16(raw, rLen, gOff, gCount)) return false;
        for (uint16_t i = 0; i < gCount; ++i) {
            uint32_t cp = 0;
            uint8_t fid = 0, gw = 0, gh = 0, oxRaw = 0, oyRaw = 0, adv = 0;
            if (!ReadU32(raw, rLen, gOff, cp) || !ReadU8(raw, rLen, gOff, fid) ||
                !ReadU8(raw, rLen, gOff, gw) || !ReadU8(raw, rLen, gOff, gh) ||
                !ReadU8(raw, rLen, gOff, oxRaw) || !ReadU8(raw, rLen, gOff, oyRaw) ||
                !ReadU8(raw, rLen, gOff, adv)) {
                return false;
            }
            size_t packedBytes = ((size_t)gw * (size_t)gh + 1) / 2;
            if (gOff + packedBytes > rLen) return false;
            uint64_t gKey = GlyphKey(fid, cp);
            if (std::binary_search(needed.begin(), needed.end(), gKey)) {
                PopupGlyph g;
                g.width = gw;
                g.height = gh;
                g.offsetX = (int8_t)oxRaw;
                g.offsetY = (int8_t)oyRaw;
                g.advanceX = adv;
                if (packedBytes > 0) {
                    g.packed.assign(raw + gOff, raw + gOff + packedBytes);
                }
                b.glyphs[gKey] = std::move(g);
            }
            gOff += packedBytes;
        }

        b.active = true;
        out = std::move(b);
        return true;
    }

    static bool FindScreenSpot(const ScreenBundle &sb, int x, int y, size_t &outSpotIdx)
    {
        if (!sb.ready || sb.spots.empty()) return false;
        float bestDistSq = 1e9f;
        size_t bestIdx = 0;
        bool foundAny = false;
        for (size_t i = 0; i < sb.spots.size(); ++i) {
            const ScreenSpotMeta &sp = sb.spots[i];
            if (!sp.hasVariants) continue;
            float dx = std::max(0.0f, std::max((float)sp.x1 - (float)x, (float)x - (float)sp.x2));
            float dy = std::max(0.0f, std::max((float)sp.y1 - (float)y, (float)y - (float)sp.y2));
            float sd = (dx * 0.65f) * (dx * 0.65f) + dy * dy;
            if (sd < bestDistSq) {
                bestDistSq = sd;
                bestIdx = i;
                foundAny = true;
            }
        }
        if (foundAny && bestDistSq <= (26.0f * 26.0f)) {
            outSpotIdx = bestIdx;
            return true;
        }
        float bestHDist = 1e9f;
        size_t bestEdgeSpot = 0;
        bool foundEdge = false;
        for (const ScreenParagraph &p : sb.paragraphs) {
            float pcy = ((float)p.y1 + (float)p.y2) * 0.5f;
            float ph = std::max(10.0f, (float)(p.y2 - p.y1));
            float dy = ((float)y > pcy) ? ((float)y - pcy) : (pcy - (float)y);
            if (dy <= std::max(16.0f, ph * 0.85f)) {
                float hDist = std::max(0.0f, std::max((float)p.x1 - (float)x, (float)x - (float)p.x2));
                if (hDist < bestHDist && hDist <= 50.0f) {
                    size_t candIdx = ((float)x <= ((float)p.x1 + (float)p.x2) * 0.5f) ? p.firstSpotIdx : p.lastSpotIdx;
                    if (candIdx < sb.spots.size() && sb.spots[candIdx].hasVariants) {
                        bestHDist = hDist;
                        bestEdgeSpot = candIdx;
                        foundEdge = true;
                    }
                }
            }
        }
        if (foundEdge) {
            outSpotIdx = bestEdgeSpot;
            return true;
        }
        return false;
    }

    static bool ParseStatusBannerPacket(const uint8_t *buf, size_t len, GlyphMap &glyphs, std::string &statusBanner, uint8_t &statusLevel)
    {
        size_t off = 0;
        uint8_t lvl = 0;
        std::string txt;
        if (!ReadU8(buf, len, off, lvl) || !ReadStrU16(buf, len, off, txt)) return false;
        if (!ParsePopupGlyphs(buf, len, off, glyphs)) return false;
        statusLevel = lvl;
        statusBanner = std::move(txt);
        return true;
    }

    static int MeasureGlyphTextWidth(const GlyphMap &glyphs, uint8_t fontId, const std::string &text)
    {
        int w = 0;
        for (uint32_t cp : Utf8ToCodepoints(text)) {
            auto it = glyphs.find(GlyphKey(fontId, cp));
            if (it != glyphs.end()) {
                w += it->second.advanceX;
            } else {
                w += (cp > 0x7E) ? 12 : 7;
            }
        }
        return w;
    }

    static std::string TruncateGlyphText(const GlyphMap &glyphs, uint8_t fontId, const std::string &text, int maxPx)
    {
        if (MeasureGlyphTextWidth(glyphs, fontId, text) <= maxPx) return text;
        std::vector<uint32_t> cps = Utf8ToCodepoints(text);
        int ellW = MeasureGlyphTextWidth(glyphs, fontId, "…");
        int w = 0;
        size_t keep = 0;
        for (size_t i = 0; i < cps.size(); ++i) {
            auto it = glyphs.find(GlyphKey(fontId, cps[i]));
            int adv = (it != glyphs.end()) ? it->second.advanceX : ((cps[i] > 0x7E) ? 12 : 7);
            if (w + adv + ellW > maxPx && i > 0) break;
            w += adv;
            keep = i + 1;
        }
        return CodepointsToUtf8(cps, 0, keep) + "…";
    }

    struct PopupTitleLayout {
        std::vector<std::string> lines;
        std::vector<std::string> posLines;
        int posY;
        int divY;
        int glossStartY;
        int visiblePosLines;
        int visibleGlossLines;
    };

    static void AppendWrappedGlyphSegment(const GlyphMap &glyphs, uint8_t fontId, const std::string &seg,
                                          int maxPx, int maxLines, std::vector<std::string> &out)
    {
        if (seg.empty() || (int)out.size() >= maxLines) return;
        std::vector<uint32_t> cps = Utf8ToCodepoints(seg);
        size_t pos = 0;
        while (pos < cps.size() && (int)out.size() < maxLines) {
            if ((int)out.size() == maxLines - 1) {
                std::string rem = CodepointsToUtf8(cps, pos, cps.size() - pos);
                out.push_back(TruncateGlyphText(glyphs, fontId, rem, maxPx));
                break;
            }
            int w = 0;
            size_t end = pos;
            while (end < cps.size()) {
                auto it = glyphs.find(GlyphKey(fontId, cps[end]));
                int adv = (it != glyphs.end()) ? (int)it->second.advanceX : ((cps[end] > 0x7E) ? ((fontId == 2) ? 18 : 12) : ((fontId == 2) ? 10 : 7));
                if (w + adv > maxPx && end > pos) break;
                w += adv;
                end++;
            }
            if (end == pos) end = pos + 1;
            out.push_back(CodepointsToUtf8(cps, pos, end - pos));
            pos = end;
        }
    }

    static void AppendWrappedPosLines(const GlyphMap &glyphs, const std::string &text,
                                      int maxPx, int maxLines, std::vector<std::string> &out)
    {
        std::string src = text.empty() ? "Word" : text;
        const bool unlimited = (maxLines <= 0);
        if (MeasureGlyphTextWidth(glyphs, 1, src) <= maxPx || maxLines == 1) {
            out.push_back((maxLines == 1) ? TruncateGlyphText(glyphs, 1, src, maxPx) : src);
            return;
        }
        std::vector<std::string> words;
        size_t s = 0;
        while (s <= src.size()) {
            size_t sp = src.find(' ', s);
            if (sp == std::string::npos) {
                words.push_back(src.substr(s));
                break;
            }
            words.push_back(src.substr(s, sp - s));
            s = sp + 1;
        }
        std::string cur;
        for (size_t wi = 0; wi < words.size() && (unlimited || (int)out.size() < maxLines); ++wi) {
            const std::string &w = words[wi];
            std::string cand = cur.empty() ? w : (cur + " " + w);
            if (MeasureGlyphTextWidth(glyphs, 1, cand) <= maxPx) {
                cur = cand;
                continue;
            }
            if (!cur.empty()) {
                if (!unlimited && (int)out.size() == maxLines - 1) {
                    std::string rem = cur;
                    for (size_t j = wi; j < words.size(); ++j) rem += " " + words[j];
                    out.push_back(TruncateGlyphText(glyphs, 1, rem, maxPx));
                    cur.clear();
                    break;
                }
                out.push_back(cur);
                cur.clear();
            }
            if (MeasureGlyphTextWidth(glyphs, 1, w) <= maxPx) {
                cur = w;
            } else {
                std::string rem = w;
                for (size_t j = wi + 1; j < words.size(); ++j) rem += " " + words[j];
                AppendWrappedGlyphSegment(glyphs, 1, rem, maxPx, unlimited ? 64 : maxLines, out);
                cur.clear();
                break;
            }
        }
        if (!cur.empty() && (unlimited || (int)out.size() < maxLines)) {
            out.push_back(cur);
        }
        if (out.empty()) out.push_back(src);
    }

    static PopupTitleLayout ComputePopupTitleLayout(const GlyphMap &glyphs, const PopupEntry &res,
                                                    int maxPx = 295, int maxLines = 3)
    {
        PopupTitleLayout tl;
        bool hasReading = (!res.reading.empty() && res.reading != res.headword);
        std::string fullTitle = hasReading ? (res.headword + " 【" + res.reading + "】") : res.headword;
        if (MeasureGlyphTextWidth(glyphs, 2, fullTitle) <= maxPx) {
            tl.lines.push_back(fullTitle);
        } else if (hasReading) {
            AppendWrappedGlyphSegment(glyphs, 2, res.headword, maxPx, maxLines, tl.lines);
            AppendWrappedGlyphSegment(glyphs, 2, "【" + res.reading + "】", maxPx, maxLines, tl.lines);
        } else {
            AppendWrappedGlyphSegment(glyphs, 2, res.headword, maxPx, maxLines, tl.lines);
        }
        if (tl.lines.empty()) tl.lines.push_back(res.headword);
        int extraY = std::max(0, (int)tl.lines.size() - 1) * 22;
        tl.posY = 64 + extraY;
        AppendWrappedPosLines(glyphs, res.pos, 292, 0, tl.posLines);
        tl.visiblePosLines = std::min(3, (int)tl.posLines.size());
        int extraPosY = std::max(0, tl.visiblePosLines - 1) * 16;
        tl.divY = 85 + extraY + extraPosY;
        tl.glossStartY = 90 + extraY + extraPosY;
        tl.visibleGlossLines = std::max(1, std::min(GLOSS_VISIBLE_LINES, (212 - tl.glossStartY + 3) / 17));
        return tl;
    }

    static void DrawGlyphText(const Screen &screen, int xOff, const GlyphMap &glyphs, uint8_t fontId,
                              const std::string &text, int startX, int startY, const Color &fg, const Color &bg, int maxRightX = 315)
    {
        int penX = startX;
        for (uint32_t cp : Utf8ToCodepoints(text)) {
            auto it = glyphs.find(GlyphKey(fontId, cp));
            if (it == glyphs.end()) {
                penX += (cp > 0x7E) ? 12 : 7;
                if (penX >= maxRightX) break;
                continue;
            }
            const PopupGlyph &g = it->second;
            if (g.width > 0 && g.height > 0 && !g.packed.empty()) {
                int gx0 = penX + g.offsetX;
                int gy0 = startY + g.offsetY;
                size_t totalPx = (size_t)g.width * (size_t)g.height;
                for (size_t p = 0; p < totalPx; ++p) {
                    uint8_t byteVal = g.packed[p >> 1];
                    uint8_t nib = ((p & 1) == 0) ? (byteVal >> 4) : (byteVal & 0x0F);
                    if (nib == 0) continue;
                    int px = gx0 + (int)(p % g.width);
                    int py = gy0 + (int)(p / g.width);
                    if (px < 2 || px >= maxRightX || py < 2 || py >= 238) continue;
                    if (nib == 15) {
                        screen.DrawPixel(px + xOff, py, fg);
                    } else {
                        uint16_t a = (uint16_t)nib * 17;
                        uint16_t inv = 255 - a;
                        Color blended(
                            (uint8_t)((bg.r * inv + fg.r * a) >> 8),
                            (uint8_t)((bg.g * inv + fg.g * a) >> 8),
                            (uint8_t)((bg.b * inv + fg.b * a) >> 8)
                        );
                        screen.DrawPixel(px + xOff, py, blended);
                    }
                }
            }
            penX += g.advanceX;
            if (penX >= maxRightX) break;
        }
    }

    struct CachedPopupState {
        bool active{false};
        uint8_t sourceScreenId{0};
        uint16_t clickX{0}, clickY{0};
        size_t spotIdx{0};
        size_t curVariantIdx{0};
        size_t curEntryIdx{0};
        int glossScrollY{0};
        int posScrollX{0};
        std::string statusBanner;
        uint8_t statusLevel{0};
    };

    static void DrawPopupView(int targetScreenId, const GlyphMap &glyphs, uint8_t sourceScreenId, uint16_t clickX, uint16_t clickY,
                              const std::string &footerLookup, const std::string &footerMode, const std::string &footerAnki,
                              const std::string &statusBanner, uint8_t statusLevel,
                              size_t numVars, size_t eIdx, int totalEntries, const PopupEntry &res,
                              int glossScrollY, int posScrollX)
    {
        const Screen &screen = (targetScreenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        int xOff = (targetScreenId == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;

        Color bgBody(20, 24, 34);
        Color bgHeader(34, 42, 64);
        Color bgFooter(28, 34, 50);
        Color borderCol = !res.found ? Color(235, 130, 90)
                        : (res.ocrDisagreement ? Color(245, 180, 75) : Color(88, 166, 255));

        screen.DrawRect(xOff, 0, POPUP_WIDTH, POPUP_HEIGHT, borderCol, true);
        screen.DrawRect(xOff + 2, 2, POPUP_WIDTH - 4, POPUP_HEIGHT - 4, bgBody, true);
        screen.DrawRect(xOff + 2, 2, POPUP_WIDTH - 4, 29, bgHeader, true);

        // Match badge [i/N]
        std::string badgeText = "[" + std::to_string((int)eIdx + 1) + "/" + std::to_string(totalEntries) + "]";
        int badgeW = MeasureGlyphTextWidth(glyphs, 0, badgeText);
        int badgeX = std::max(200, 312 - badgeW);
        Color badgeCol = (totalEntries > 1) ? Color(255, 220, 110) : Color(150, 175, 210);
        DrawGlyphText(screen, xOff, glyphs, 0, badgeText, badgeX, 7, badgeCol, bgHeader);

        // OCR badge (Gemini / [4/4✓] / [OCR 1/3!])
        int ocrBadgeW = 0;
        if (!res.ocrBadge.empty()) {
            ocrBadgeW = MeasureGlyphTextWidth(glyphs, 0, res.ocrBadge);
            int ocrBadgeX = std::max(140, badgeX - ocrBadgeW - 5);
            Color ocrCol = (res.ocrDisagreement && numVars > 1) ? Color(255, 175, 80) : Color(125, 230, 165);
            DrawGlyphText(screen, xOff, glyphs, 0, res.ocrBadge, ocrBadgeX, 7, ocrCol, bgHeader);
        }

        // Header label
        std::string surfInfo;
        if (res.headword == "Selection Translation") {
            surfInfo = "Selection: " + res.matchedSurface;
        } else if (!res.matchedSurface.empty() && res.matchedSurface != res.headword) {
            surfInfo = "Match: " + res.matchedSurface + " -> " + res.headword;
        } else {
            surfInfo = "Text: " + res.contextText;
        }
        std::string tagStr;
        if (res.headword == "Selection Translation") {
            tagStr = "[Translate] ";
        } else if (!res.rankJlpt.empty()) {
            tagStr = "[" + res.rankJlpt + "] ";
        }
        int maxHdrW = std::max(125, 312 - badgeW - ocrBadgeW - 14);
        std::string hdrText = tagStr + surfInfo;
        hdrText = TruncateGlyphText(glyphs, 0, hdrText, maxHdrW);
        DrawGlyphText(screen, xOff, glyphs, 0, hdrText, 8, 7, Color(185, 215, 255), bgHeader, badgeX - ocrBadgeW - 4);

        // Title (headword + reading) — wrap to lines below instead of truncating
        PopupTitleLayout tl = ComputePopupTitleLayout(glyphs, res);
        for (size_t i = 0; i < tl.lines.size(); ++i) {
            DrawGlyphText(screen, xOff, glyphs, 2, tl.lines[i], 12, 36 + (int)i * 22, Color(255, 230, 115), bgBody, 312);
        }

        // Grammar / POS word-wrapped lines (scrollable via D-Pad Left / Right)
        int totalPos = (int)tl.posLines.size();
        int maxPosScroll = std::max(0, totalPos - tl.visiblePosLines);
        int posOff = std::max(0, std::min(posScrollX, maxPosScroll));
        for (int i = 0; i < tl.visiblePosLines && (posOff + i) < totalPos; ++i) {
            DrawGlyphText(screen, xOff, glyphs, 1, tl.posLines[(size_t)(posOff + i)], 12, tl.posY + i * 16, Color(125, 210, 175), bgBody, 309);
        }
        if (maxPosScroll > 0) {
            int ptTop = tl.posY;
            int ptH = std::max(12, tl.visiblePosLines * 16 - 2);
            screen.DrawRect(xOff + 311, ptTop, 4, ptH, Color(38, 46, 68), true);
            int thumbH = std::max(8, (ptH * tl.visiblePosLines) / totalPos);
            int thumbY = ptTop + ((ptH - thumbH) * posOff) / maxPosScroll;
            screen.DrawRect(xOff + 311, thumbY, 4, thumbH, Color(125, 210, 175), true);
        }

        // Divider line
        screen.DrawRect(xOff + 12, tl.divY, 296, 1, Color(55, 68, 95), true);

        // Vertically scrollable gloss lines
        int totalLines = (int)res.wrappedLines.size();
        int maxGlossY = std::max(0, totalLines - tl.visibleGlossLines);
        int gOff = std::max(0, std::min(glossScrollY, maxGlossY));
        int visCount = std::min(tl.visibleGlossLines, totalLines - gOff);
        int yCur = tl.glossStartY;
        for (int i = 0; i < visCount; ++i) {
            const std::string &ln = res.wrappedLines[(size_t)(gOff + i)];
            Color lc(235, 240, 248);
            if (ln.compare(0, 3, "\xE2\x98\x85") == 0) {         // ★
                lc = Color(255, 195, 95);
            } else if (ln.compare(0, 6, "\xE2\x94\x80\xE2\x94\x80") == 0) { // ──
                lc = Color(120, 195, 255);
            } else if (ln.compare(0, 3, "\xE2\x80\xA2") == 0) {  // •
                lc = Color(255, 225, 135);
            }
            DrawGlyphText(screen, xOff, glyphs, 1, ln, 12, yCur, lc, bgBody, 309);
            yCur += 17;
        }

        // Scrollbar
        if (maxGlossY > 0) {
            int trackTop = tl.glossStartY;
            int trackH = std::max(24, 206 - tl.glossStartY);
            screen.DrawRect(xOff + 311, trackTop, 4, trackH, Color(38, 46, 68), true);
            int thumbH = std::max(14, (trackH * tl.visibleGlossLines) / std::max(1, totalLines));
            int thumbY = trackTop + ((trackH - thumbH) * gOff) / maxGlossY;
            screen.DrawRect(xOff + 311, thumbY, 4, thumbH, Color(88, 166, 255), true);
        }

        // Footer bar / status banner
        screen.DrawRect(xOff + 2, 214, POPUP_WIDTH - 4, 24, bgFooter, true);
        if (!statusBanner.empty()) {
            Color bCol = (statusLevel == 2) ? Color(255, 160, 120)
                       : ((statusLevel == 1) ? Color(255, 225, 110) : Color(120, 240, 165));
            std::string bDisp = TruncateGlyphText(glyphs, 0, statusBanner, 304);
            DrawGlyphText(screen, xOff, glyphs, 0, bDisp, 8, 219, bCol, bgFooter, 316);
        } else {
            std::string footer;
            if (res.ocrDisagreement) {
                footer = (res.headword == "Selection Translation")
                       ? ("[" + footerLookup + "]Box [ZL/ZR]OCR [L/R]Vocab [DPad]Scrl [" + footerAnki + "]Anki")
                       : ("[" + footerLookup + "]Word [ZL/ZR]OCR [L/R]Match [DPad]Scrl [" + footerAnki + "]Anki");
            } else {
                footer = (res.headword == "Selection Translation")
                       ? ("[" + footerLookup + "]Box [" + footerMode + "]Dict [L/R]Vocab [DPad]Scrl [" + footerAnki + "]Anki")
                       : ("[" + footerLookup + "]Word [" + footerMode + "]Box [L/R]Match [DPad]Scrl [" + footerAnki + "]Anki");
            }
            DrawGlyphText(screen, xOff, glyphs, 0, footer, 6, 219, Color(145, 160, 185), bgFooter, 316);
        }
    }

    static void DrawActivePopup(int targetScreenId, const PopupBundle &popupBundle)
    {
        if (popupBundle.active && !popupBundle.variants.empty()) {
            size_t vIdx = std::min(popupBundle.curVariantIdx, popupBundle.variants.size() - 1);
            const PopupVariant &var = popupBundle.variants[vIdx];
            if (var.entries.empty()) return;
            size_t eIdx = std::min(popupBundle.curEntryIdx, var.entries.size() - 1);
            DrawPopupView(targetScreenId, popupBundle.glyphs, popupBundle.sourceScreenId, popupBundle.x, popupBundle.y,
                          popupBundle.footerLookup, popupBundle.footerMode, popupBundle.footerAnki,
                          popupBundle.statusBanner, popupBundle.statusLevel,
                          popupBundle.variants.size(), eIdx, (int)var.entries.size(), var.entries[eIdx],
                          popupBundle.glossScrollY, popupBundle.posScrollX);
        }
    }

    static inline bool IsKanjiCodepoint(uint32_t cp)
    {
        return (cp >= 0x4E00 && cp <= 0x9FFF) ||
               (cp >= 0x3400 && cp <= 0x4DBF) ||
               (cp >= 0xF900 && cp <= 0xFAFF) ||
               (cp == 0x3005);
    }

    static bool TryGetKanjiInText(const GlyphMap &glyphs, uint8_t fontId, const std::string &text,
                                  int startX, int startY, int fontHeight, int popX, int popY,
                                  uint32_t &outCp, int maxRightX = 315)
    {
        if (popY < startY - 2 || popY >= startY + fontHeight + 2) return false;
        int penX = startX;
        for (uint32_t cp : Utf8ToCodepoints(text)) {
            auto it = glyphs.find(GlyphKey(fontId, cp));
            int adv = (it != glyphs.end()) ? (int)it->second.advanceX : ((cp > 0x7E) ? ((fontId == 2) ? 18 : 12) : ((fontId == 2) ? 10 : 7));
            if (popX >= penX - 1 && popX < penX + adv + 1) {
                if (IsKanjiCodepoint(cp)) {
                    outCp = cp;
                    return true;
                }
                return false;
            }
            penX += adv;
            if (penX >= maxRightX) break;
        }
        return false;
    }

    struct OfflineKanjiHotspot {
        int x1, y1, x2, y2;
        uint32_t cp;
    };

    static int TallMeasureText(OfflineFont::FontPack &fp,
                               std::unordered_map<uint64_t, OfflineFont::GlyphData> &fcache,
                               uint8_t fontId, const std::string &text)
    {
        fp.LoadGlyphsForText(fontId, text, fcache);
        int w = 0;
        for (uint32_t cp : Utf8ToCodepoints(text)) {
            auto it = fcache.find(((uint64_t)fontId << 32) | (uint64_t)cp);
            w += (it != fcache.end()) ? (int)it->second.advanceX : ((cp > 0x7E) ? 12 : 7);
        }
        return w;
    }

    static std::vector<std::string> TallWrapItems(OfflineFont::FontPack &fp,
                                                  std::unordered_map<uint64_t, OfflineFont::GlyphData> &fcache,
                                                  uint8_t fontId, const std::vector<std::string> &items,
                                                  const std::string &sep, int maxW)
    {
        std::vector<std::string> lines;
        std::string cur;
        for (const auto &it : items) {
            std::string cand = cur.empty() ? it : (cur + sep + it);
            if (TallMeasureText(fp, fcache, fontId, cand) <= maxW) {
                cur = cand;
            } else {
                if (!cur.empty()) lines.push_back(cur);
                cur = it;
            }
        }
        if (!cur.empty()) lines.push_back(cur);
        return lines;
    }

    static int DrawOfflineKanjiToScreen(int targetScreenId, const OfflineDict::KanjiDetails &kd,
                                        OfflineFont::FontPack &fp, int scrollY,
                                        std::vector<OfflineKanjiHotspot> &outHotspots)
    {
        outHotspots.clear();
        std::unordered_map<uint64_t, OfflineFont::GlyphData> fcache;

        const Screen &screen = (targetScreenId == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
        const int xOff = (targetScreenId == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;
        static const int HEADER_HEIGHT   = 32;
        static const int FOOTER_SCREEN_Y = 216;

        auto scrFillRect = [&](int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, int clipY0, int clipY1) {
            int x0 = std::max(0, x), y0 = std::max(clipY0, y);
            int x1 = std::min(POPUP_WIDTH, x + w), y1 = std::min(clipY1, y + h);
            Color col(r, g, b);
            for (int py = y0; py < y1; ++py) {
                for (int px = x0; px < x1; ++px) {
                    screen.DrawPixel(xOff + px, py, col);
                }
            }
        };

        auto scrDrawOutline = [&](int x, int y, int w, int h, uint8_t r, uint8_t g, uint8_t b, int clipY0, int clipY1) {
            scrFillRect(x, y, w, 1, r, g, b, clipY0, clipY1);
            scrFillRect(x, y + h - 1, w, 1, r, g, b, clipY0, clipY1);
            scrFillRect(x, y, 1, h, r, g, b, clipY0, clipY1);
            scrFillRect(x + w - 1, y, 1, h, r, g, b, clipY0, clipY1);
        };

        auto scrDrawText = [&](uint8_t fontId, const std::string &text, int startX, int drawY,
                               uint8_t fr, uint8_t fg, uint8_t fb, uint8_t bgR, uint8_t bgG, uint8_t bgB,
                               int maxRightX, int clipY0, int clipY1,
                               std::vector<OfflineKanjiHotspot> *hotspots = nullptr, int lineH = 14, int hotspotY = 0) {
            fp.LoadGlyphsForText(fontId, text, fcache);
            int penX = startX;
            for (uint32_t cp : Utf8ToCodepoints(text)) {
                uint64_t key = ((uint64_t)fontId << 32) | (uint64_t)cp;
                auto it = fcache.find(key);
                int adv = (it != fcache.end()) ? (int)it->second.advanceX : ((cp > 0x7E) ? 12 : 7);
                if (penX + adv > maxRightX) break;
                if (hotspots && (IsKanjiCodepoint(cp) || (cp >= 0x2E80 && cp <= 0x2FDF))) {
                    hotspots->push_back({penX - 1, hotspotY - 1, penX + adv + 1, hotspotY + lineH, cp});
                }
                if (it != fcache.end()) {
                    const OfflineFont::GlyphData &g = it->second;
                    if (g.width > 0 && g.height > 0 && !g.packed.empty()) {
                        int gx0 = penX + g.offsetX;
                        int gy0 = drawY + g.offsetY;
                        size_t totalPx = (size_t)g.width * g.height;
                        for (size_t p = 0; p < totalPx; ++p) {
                            uint8_t byteVal = g.packed[p >> 1];
                            uint8_t nib = ((p & 1) == 0) ? (byteVal >> 4) : (byteVal & 0x0F);
                            if (nib == 0) continue;
                            int px = gx0 + (int)(p % g.width);
                            int py = gy0 + (int)(p / g.width);
                            if (px < 2 || px >= maxRightX || py < clipY0 || py >= clipY1) continue;
                            if (nib == 15) {
                                screen.DrawPixel(xOff + px, py, Color(fr, fg, fb));
                            } else {
                                uint16_t a = (uint16_t)nib * 17;
                                uint16_t inv = 255 - a;
                                screen.DrawPixel(xOff + px, py, Color(
                                    (u8)((bgR * inv + fr * a) >> 8),
                                    (u8)((bgG * inv + fg * a) >> 8),
                                    (u8)((bgB * inv + fb * a) >> 8)));
                            }
                        }
                    }
                }
                penX += adv;
            }
            return penX;
        };

        // 1. Pinned header (y=0..31)
        scrFillRect(0, 0, POPUP_WIDTH, HEADER_HEIGHT, 34, 42, 64, 0, HEADER_HEIGHT);
        scrDrawText(1, "[Kanji Details]  " + kd.literal, 10, 8, 185, 215, 255, 34, 42, 64, 245, 2, HEADER_HEIGHT - 1);
        scrDrawText(0, "[B: Close]", 250, 9, 150, 175, 210, 34, 42, 64, 316, 2, HEADER_HEIGHT - 1);

        // 2. Scrollable body background (y=32..215)
        scrFillRect(0, HEADER_HEIGHT, POPUP_WIDTH, FOOTER_SCREEN_Y - HEADER_HEIGHT, 20, 24, 34, HEADER_HEIGHT, FOOTER_SCREEN_Y);

        // Right column (x=140, maxW=168)
        const int rx = 140;
        const int rMaxW = 168;
        int yCur = 36;

        std::vector<std::string> metaParts;
        if (kd.jlpt > 0) metaParts.push_back("JLPT N" + std::to_string(kd.jlpt));
        if (kd.grade > 0) metaParts.push_back("Grade " + std::to_string(kd.grade));
        if (kd.freq > 0) metaParts.push_back("Freq #" + std::to_string(kd.freq));
        if (metaParts.empty()) metaParts.push_back("General Kanji");
        for (const auto &ln : TallWrapItems(fp, fcache, 0, metaParts, " · ", rMaxW)) {
            scrDrawText(0, ln, rx, yCur - scrollY, 255, 220, 110, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y, &outHotspots, 13, yCur);
            yCur += 14;
        }
        yCur += 2;

        auto splitMidDot = [](const std::string &s) -> std::vector<std::string> {
            std::vector<std::string> v;
            size_t p = 0;
            while (p < s.size()) {
                size_t k = s.find("・", p);
                if (k == std::string::npos) { v.push_back(s.substr(p)); break; }
                if (k > p) v.push_back(s.substr(p, k - p));
                p = k + 3;
            }
            return v;
        };

        auto drawReadings = [&](const char *lbl, const std::string &joined, uint8_t cr, uint8_t cg, uint8_t cb) {
            if (joined.empty()) return;
            auto items = splitMidDot(joined);
            auto lines = TallWrapItems(fp, fcache, 1, items, "・", rMaxW - 22);
            for (size_t i = 0; i < lines.size(); ++i) {
                if (i == 0) {
                    scrDrawText(0, lbl, rx, yCur - scrollY, 125, 210, 175, 20, 24, 34, rx + 22, HEADER_HEIGHT, FOOTER_SCREEN_Y);
                }
                scrDrawText(1, lines[i], rx + 22, yCur - scrollY, cr, cg, cb, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y, &outHotspots, 15, yCur);
                yCur += 16;
            }
        };
        drawReadings("音:", kd.onReadings, 255, 230, 115);
        drawReadings("訓:", kd.kunReadings, 255, 230, 115);
        drawReadings("名:", kd.nanori, 215, 225, 235);

        yCur += 4;
        scrFillRect(rx, yCur - 2 - scrollY, 168, 1, 40, 50, 70, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        std::string strkLbl = (kd.strokes > 0) ? ("Strokes: " + std::to_string(kd.strokes)) : "Strokes: -";
        scrDrawText(0, strkLbl, rx, yCur - scrollY, 200, 220, 240, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        yCur += 14;

        std::string radLbl = "Radical: -";
        if (!kd.radChar.empty() && !kd.radBase.empty() && kd.radChar != kd.radBase && kd.radNum > 0)
            radLbl = "Radical: " + kd.radChar + " (" + kd.radBase + ") #" + std::to_string(kd.radNum);
        else if (!kd.radChar.empty() && kd.radNum > 0)
            radLbl = "Radical: " + kd.radChar + " (#" + std::to_string(kd.radNum) + ")";
        else if (kd.radNum > 0)
            radLbl = "Radical: #" + std::to_string(kd.radNum);

        int radY0 = yCur;
        scrDrawText(0, radLbl, rx, yCur - scrollY, 160, 185, 215, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y, &outHotspots, 14, yCur);
        yCur += 14;
        if (!kd.radReading.empty() || !kd.radMeaning.empty()) {
            std::vector<std::string> rsub;
            if (!kd.radReading.empty()) rsub.push_back(kd.radReading);
            if (!kd.radMeaning.empty()) rsub.push_back("(" + kd.radMeaning + ")");
            for (const auto &ln : TallWrapItems(fp, fcache, 0, rsub, " ", rMaxW)) {
                scrDrawText(0, ln, rx, yCur - scrollY, 140, 170, 200, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y);
                yCur += 13;
            }
        }
        if (!kd.radChar.empty()) {
            auto rCps = Utf8ToCodepoints(kd.radChar);
            if (!rCps.empty()) outHotspots.push_back({rx - 2, radY0 - 2, 312, yCur + 1, rCps[0]});
        }
        yCur += 4;

        // Meanings (full width below stroke box)
        int yMean = std::max(yCur + 8, 170);
        scrFillRect(8, yMean - 4 - scrollY, 304, 1, 55, 68, 95, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        scrDrawText(0, "Meanings:", 10, yMean - scrollY, 120, 195, 255, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        std::string meanStr = kd.meanings.empty() ? "(No English meanings in Kanjidic)" : kd.meanings;
        int yM = yMean + 14;
        for (const auto &ln : OfflineDict::WrapPopupLines(meanStr, 43)) {
            if (yM + 14 > KANJI_TALL_HEIGHT - 26) break;
            scrDrawText(1, ln, 12, yM - scrollY, 240, 245, 255, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y, &outHotspots, 14, yM);
            yM += 14;
        }

        // Components & Sound Clue
        const int maxBodyY = KANJI_TALL_HEIGHT - 26;
        if ((!kd.components.empty() || !kd.phonetic.empty()) && yM + 22 <= maxBodyY) {
            scrFillRect(8, yM + 3 - scrollY, 304, 1, 55, 68, 95, HEADER_HEIGHT, FOOTER_SCREEN_Y);
            yM += 7;
            if (!kd.components.empty() && yM + 14 <= maxBodyY) {
                scrDrawText(0, "Components:", 10, yM - scrollY, 120, 195, 255, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y);
                yM += 14;
                for (const auto &ln : TallWrapItems(fp, fcache, 1, kd.components, "  ", 296)) {
                    if (yM + 15 > maxBodyY) break;
                    scrDrawText(1, ln, 12, yM - scrollY, 235, 240, 248, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y, &outHotspots, 15, yM);
                    yM += 15;
                }
            }
            if (!kd.phonetic.empty() && yM + 16 <= maxBodyY) {
                scrDrawText(0, "Sound Clue: ", 10, yM - scrollY, 125, 230, 165, 20, 24, 34, 110, HEADER_HEIGHT, FOOTER_SCREEN_Y);
                int lblW = TallMeasureText(fp, fcache, 0, "Sound Clue: ");
                scrDrawText(1, kd.phonetic, 10 + lblW, yM - 1 - scrollY, 255, 230, 115, 20, 24, 34, 312, HEADER_HEIGHT, FOOTER_SCREEN_Y, &outHotspots, 15, yM - 1);
                yM += 16;
            }
        }
        int contentHeight = std::min(yM + 4, KANJI_TALL_HEIGHT);

        // Stroke order diagram box (8..134, 36..162)
        scrFillRect(8, 36 - scrollY, 126, 126, 14, 17, 24, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        scrDrawOutline(8, 36 - scrollY, 126, 126, 55, 68, 95, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        scrFillRect(12, 99 - scrollY, 118, 1, 35, 45, 60, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        scrFillRect(71, 40 - scrollY, 1, 118, 35, 45, 60, HEADER_HEIGHT, FOOTER_SCREEN_Y);

        if (kd.strokeBits120.size() == 14400) {
            for (int sy = 0; sy < 120; ++sy) {
                int py = 39 + sy - scrollY;
                if (py < HEADER_HEIGHT || py >= FOOTER_SCREEN_Y) continue;
                const uint8_t *srow = kd.strokeBits120.data() + sy * 120;
                for (int sx = 0; sx < 120; ++sx) {
                    uint8_t a = srow[sx];
                    if (a == 0) continue;
                    if (a == 255) {
                        screen.DrawPixel(xOff + 11 + sx, py, Color(255, 255, 255));
                    } else {
                        uint16_t inv = 255 - a;
                        uint16_t fg = (uint16_t)a * 255;
                        screen.DrawPixel(xOff + 11 + sx, py, Color(
                            (u8)((14 * inv + fg) >> 8),
                            (u8)((17 * inv + fg) >> 8),
                            (u8)((24 * inv + fg) >> 8)));
                    }
                }
            }
        } else if (kd.strokeBits120.size() == 1800) {
            for (int sy = 0; sy < 120; ++sy) {
                int py = 39 + sy - scrollY;
                if (py < HEADER_HEIGHT || py >= FOOTER_SCREEN_Y) continue;
                const uint8_t *srow = kd.strokeBits120.data() + sy * 15;
                for (int sx = 0; sx < 120; ++sx) {
                    if ((srow[sx >> 3] >> (7 - (sx & 7))) & 1) {
                        screen.DrawPixel(xOff + 11 + sx, py, Color(255, 255, 255));
                    }
                }
            }
        } else {
            scrDrawText(2, kd.literal, 60, 88 - scrollY, 255, 255, 255, 14, 17, 24, 130, HEADER_HEIGHT, FOOTER_SCREEN_Y);
        }

        // 3. Pinned footer (y=216..239)
        scrFillRect(0, FOOTER_SCREEN_Y, POPUP_WIDTH, POPUP_HEIGHT - FOOTER_SCREEN_Y, 28, 34, 50, FOOTER_SCREEN_Y, POPUP_HEIGHT);
        scrDrawText(0, "X: Add Kanji to Anki", 8, FOOTER_SCREEN_Y + 5, 125, 230, 165, 28, 34, 50, 312, FOOTER_SCREEN_Y, POPUP_HEIGHT - 2);

        // 4. Fixed border overlay (2px light-blue) + header/footer divider lines
        Color borderCol(88, 166, 255);
        for (int x = 0; x < POPUP_WIDTH; ++x) {
            screen.DrawPixel(xOff + x, 0, borderCol);
            screen.DrawPixel(xOff + x, 1, borderCol);
            screen.DrawPixel(xOff + x, POPUP_HEIGHT - 2, borderCol);
            screen.DrawPixel(xOff + x, POPUP_HEIGHT - 1, borderCol);
        }
        for (int y = 0; y < POPUP_HEIGHT; ++y) {
            screen.DrawPixel(xOff + 0, y, borderCol);
            screen.DrawPixel(xOff + 1, y, borderCol);
            screen.DrawPixel(xOff + POPUP_WIDTH - 2, y, borderCol);
            screen.DrawPixel(xOff + POPUP_WIDTH - 1, y, borderCol);
        }
        for (int x = 2; x < POPUP_WIDTH - 2; ++x) {
            screen.DrawPixel(xOff + x, HEADER_HEIGHT - 1, borderCol);
            screen.DrawPixel(xOff + x, FOOTER_SCREEN_Y, borderCol);
        }

        return contentHeight;
    }

    static bool TryGetKanjiAtPopupCoord(int popX, int popY, const GlyphMap &glyphs,
                                        const PopupEntry &res, int glossScrollY, int posScrollX,
                                        uint32_t &outKanji)
    {
        // 1. Title (headword + reading) starting at y=36, fontId=2
        PopupTitleLayout tl = ComputePopupTitleLayout(glyphs, res);
        for (size_t i = 0; i < tl.lines.size(); ++i) {
            if (TryGetKanjiInText(glyphs, 2, tl.lines[i], 12, 34 + (int)i * 22, 22, popX, popY, outKanji, 312)) {
                return true;
            }
        }

        // 2. Header label at y=7, fontId=0
        std::string surfInfo;
        if (res.headword == "Selection Translation") {
            surfInfo = "Selection: " + res.matchedSurface;
        } else if (!res.matchedSurface.empty() && res.matchedSurface != res.headword) {
            surfInfo = "Match: " + res.matchedSurface + " -> " + res.headword;
        } else {
            surfInfo = "Text: " + res.contextText;
        }
        std::string tagStr;
        if (res.headword == "Selection Translation") {
            tagStr = "[Translate] ";
        } else if (!res.rankJlpt.empty()) {
            tagStr = "[" + res.rankJlpt + "] ";
        }
        std::string hdrText = tagStr + surfInfo;
        hdrText = TruncateGlyphText(glyphs, 0, hdrText, 300);
        if (TryGetKanjiInText(glyphs, 0, hdrText, 8, 4, 24, popX, popY, outKanji, 310)) {
            return true;
        }

        // 3. POS lines starting at tl.posY, fontId=1
        int totalPos = (int)tl.posLines.size();
        int maxPosScroll = std::max(0, totalPos - tl.visiblePosLines);
        int posOff = std::max(0, std::min(posScrollX, maxPosScroll));
        for (int i = 0; i < tl.visiblePosLines && (posOff + i) < totalPos; ++i) {
            if (TryGetKanjiInText(glyphs, 1, tl.posLines[(size_t)(posOff + i)], 12, tl.posY + i * 16 - 2, 18, popX, popY, outKanji, 309)) {
                return true;
            }
        }

        // 4. Vertically scrollable gloss lines starting at tl.glossStartY, fontId=1
        int totalLines = (int)res.wrappedLines.size();
        int maxGlossY = std::max(0, totalLines - tl.visibleGlossLines);
        int gOff = std::max(0, std::min(glossScrollY, maxGlossY));
        int visCount = std::min(tl.visibleGlossLines, totalLines - gOff);
        int yCur = tl.glossStartY;
        for (int i = 0; i < visCount; ++i) {
            const std::string &ln = res.wrappedLines[(size_t)(gOff + i)];
            if (TryGetKanjiInText(glyphs, 1, ln, 12, yCur - 2, 19, popX, popY, outKanji, 309)) {
                return true;
            }
            yCur += 17;
        }

        return false;
    }

    struct BufferState {
        bool hasCursor{false};
        bool hasCursorBg{false};
        int  curScreen{0};
        int  curX{0}, curY{0};
        u8   cursorBg[CURSOR_SIZE * CURSOR_SIZE * 3]{};

        bool hasSelBox{false};
        SelBoxState selbox;

        bool hasBgToast{false};
    };

    // =========================================================================
    // QR Code Scanning & Parsing
    // =========================================================================

    static bool IsValidPsk(const std::string &psk)
    {
        if (psk.length() < 20 || psk.length() > OCR_PSK_MAX_LEN) return false;
        for (char c : psk) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '=')) {
                return false;
            }
        }
        return true;
    }

    static bool IsValidHost(const std::string &host)
    {
        if (host.empty() || host.length() > 64) return false;
        for (char c : host) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) {
                return false;
            }
        }
        return true;
    }

    static bool ParseKeyValue(const std::string &str, const std::string &key, std::string &out_val)
    {
        size_t pos = str.find(key + "=");
        if (pos == std::string::npos) return false;
        pos += key.length() + 1;
        size_t end = str.find_first_of(";,\r\n& ", pos);
        if (end == std::string::npos) end = str.length();
        out_val = str.substr(pos, end - pos);
        return true;
    }

    static bool ParseJsonValue(const std::string &json, const std::string &key, std::string &out_val)
    {
        std::string needle = "\"" + key + "\"";
        size_t pos = json.find(needle);
        if (pos == std::string::npos) return false;
        pos = json.find(":", pos);
        if (pos == std::string::npos) return false;
        pos = json.find("\"", pos);
        if (pos == std::string::npos) return false;
        pos++;
        size_t end = json.find("\"", pos);
        if (end == std::string::npos) return false;
        out_val = json.substr(pos, end - pos);
        return true;
    }

    static void OCR_ParseQrPayload(const std::string &payload, std::string &out_psk, std::string &out_lan, std::string &out_wan)
    {
        out_psk.clear();
        out_lan.clear();
        out_wan.clear();

        // 1. Format: 3DSOCR:lan=<ip>:<port>;wan=<ip>:<port>;psk=<base64>
        if (payload.compare(0, 7, "3DSOCR:") == 0) {
            std::string sub = payload.substr(7);
            ParseKeyValue(sub, "lan", out_lan);
            ParseKeyValue(sub, "wan", out_wan);
            ParseKeyValue(sub, "psk", out_psk);
            return;
        }

        // 2. Format: JSON {"lan":"...", "wan":"...", "psk":"..."}
        if (!payload.empty() && payload[0] == '{') {
            ParseJsonValue(payload, "lan", out_lan);
            ParseJsonValue(payload, "wan", out_wan);
            ParseJsonValue(payload, "psk", out_psk);
            return;
        }

        // 3. Format: ocr://lan_ip:port/wan_ip:port?psk=<base64>
        if (payload.compare(0, 6, "ocr://") == 0) {
            std::string sub = payload.substr(6);
            size_t slash = sub.find('/');
            size_t qmark = sub.find("?psk=");
            if (slash != std::string::npos) {
                out_lan = sub.substr(0, slash);
                if (qmark != std::string::npos && qmark > slash) {
                    out_wan = sub.substr(slash + 1, qmark - (slash + 1));
                    out_psk = sub.substr(qmark + 5);
                } else {
                    out_wan = sub.substr(slash + 1);
                }
            }
            return;
        }

        // 4. Fallback: Assume the whole payload is a raw PSK if sufficiently long
        if (payload.length() >= 20 && payload.find(' ') == std::string::npos) {
            out_psk = payload;
        }
    }

    static int recv_encrypted_frame(int sock, sha256_stream_t *rx, void *buf, size_t len);
    static int OCR_ConnectServer(std::string *out_diag);
    static bool OCR_PerformHandshake(int sock, sha256_stream_t *tx, sha256_stream_t *rx);

    static void OCR_GetDeviceIdentity(std::string &outId, std::string &outName, std::string &outModel)
    {
        outId.clear();
        outName.clear();
        outModel.clear();

        if (R_SUCCEEDED(cfguInit())) {
            u64 consoleHash = 0;
            if (R_SUCCEEDED(CFGU_GenHashConsoleUnique(0x3D50C801, &consoleHash))) {
                char idBuf[20];
                snprintf(idBuf, sizeof(idBuf), "%016llX", (unsigned long long)consoleHash);
                outId = idBuf;
            }

            u16 rawName[14];
            memset(rawName, 0, sizeof(rawName));
            if (R_SUCCEEDED(CFGU_GetConfigInfoBlk2(0x1C, 0x000A0000, rawName))) {
                for (int i = 0; i < 10; ++i) {
                    u16 ch = rawName[i];
                    if (ch == 0) break;
                    if (ch == '\r' || ch == '\n') continue;
                    if (ch < 0x80) {
                        outName.push_back((char)ch);
                    } else if (ch < 0x800) {
                        outName.push_back((char)(0xC0 | (ch >> 6)));
                        outName.push_back((char)(0x80 | (ch & 0x3F)));
                    } else {
                        outName.push_back((char)(0xE0 | (ch >> 12)));
                        outName.push_back((char)(0x80 | ((ch >> 6) & 0x3F)));
                        outName.push_back((char)(0x80 | (ch & 0x3F)));
                    }
                }
            }

            u8 model = 0xFF;
            if (R_SUCCEEDED(CFGU_GetSystemModel(&model))) {
                switch (model) {
                    case 0: outModel = "Old 3DS"; break;
                    case 1: outModel = "Old 3DS XL"; break;
                    case 2: outModel = "New 3DS"; break;
                    case 3: outModel = "2DS"; break;
                    case 4: outModel = "New 3DS XL"; break;
                    case 5: outModel = "New 2DS XL"; break;
                    default: outModel = "3DS"; break;
                }
            }
            cfguExit();
        }

        if (outId.empty()) {
            char idBuf[64];
            memset(idBuf, 0, sizeof(idBuf));
            File file;
            if (File::Open(file, OCR_DEVICE_ID_SD_PATH, File::READ) == File::SUCCESS) {
                u64 sz = file.GetSize();
                if (sz > 0 && sz < sizeof(idBuf)) {
                    file.Read(idBuf, (u32)sz);
                }
                file.Close();
            } else {
                FILE *fp = fopen(OCR_DEVICE_ID_SD_PATH, "r");
                if (fp) {
                    fread(idBuf, 1, sizeof(idBuf) - 1, fp);
                    fclose(fp);
                }
            }
            outId = TrimWhitespace(std::string(idBuf));
            if (outId.empty()) {
                u8 rnd[8];
                bool got_rnd = false;
                if (R_SUCCEEDED(psInit())) {
                    if (R_SUCCEEDED(PS_GenerateRandomBytes(rnd, sizeof(rnd)))) {
                        got_rnd = true;
                    }
                    psExit();
                }
                if (!got_rnd && R_SUCCEEDED(sslcInit(0))) {
                    if (R_SUCCEEDED(sslcGenerateRandomData(rnd, sizeof(rnd)))) {
                        got_rnd = true;
                    }
                    sslcExit();
                }
                if (!got_rnd) {
                    u64 tk = svcGetSystemTick();
                    memcpy(rnd, &tk, sizeof(rnd));
                }
                char genBuf[20];
                snprintf(genBuf, sizeof(genBuf), "%02X%02X%02X%02X%02X%02X%02X%02X",
                         rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
                outId = genBuf;
                File wf;
                if (File::Open(wf, OCR_DEVICE_ID_SD_PATH, File::WRITE | File::CREATE | File::TRUNCATE) == File::SUCCESS) {
                    wf.Write(outId.c_str(), outId.size());
                    wf.Close();
                } else {
                    FILE *fp = fopen(OCR_DEVICE_ID_SD_PATH, "w");
                    if (fp) {
                        fputs(outId.c_str(), fp);
                        fclose(fp);
                    }
                }
            }
        }

        outName = TrimWhitespace(outName);
        if (outName.empty()) outName = "3DS";
        if (outModel.empty()) outModel = "3DS";
    }

    static std::string OCR_BuildDeviceInfoPayload(std::string *outName = nullptr)
    {
        std::string devId, devName, devModel;
        OCR_GetDeviceIdentity(devId, devName, devModel);
        if (outName) *outName = devName;
        std::string payload = devId + "\n" + devName + "\n" + devModel;
        if (payload.size() > 256) payload.resize(256);
        return payload;
    }

    static bool OCR_SendDeviceInfo(int sock, sha256_stream_t *tx)
    {
        if (sock < 0 || tx == nullptr) return false;
        std::string payload = OCR_BuildDeviceInfoPayload();
        uint16_t len = (uint16_t)payload.size();
        uint8_t hdr[5] = {
            CMD_SET_DEVICE_INFO,
            (uint8_t)((len >> 8) & 0xFF),
            (uint8_t)(len & 0xFF),
            0,
            0
        };
        if (send_encrypted_frame(sock, tx, hdr, sizeof(hdr)) < 0) return false;
        return send_encrypted_frame(sock, tx, payload.data(), len) >= 0;
    }

    static bool OCR_PingServerPairing(std::string &outName)
    {
        std::string payload = OCR_BuildDeviceInfoPayload(&outName);
        int sock = OCR_ConnectServer(nullptr);
        if (sock < 0) return false;

        sha256_stream_t tx, rx;
        bool ok = OCR_PerformHandshake(sock, &tx, &rx);
        if (ok) {
            const uint8_t magic[8] = { 'P', 'A', 'I', 'R', 'P', 'I', 'N', 'G' };
            uint16_t netLen = htons((uint16_t)payload.size());
            uint8_t ack = 0;
            ok = (send_encrypted_frame(sock, &tx, magic, sizeof(magic)) >= 0) &&
                 (send_encrypted_frame(sock, &tx, &netLen, sizeof(netLen)) >= 0) &&
                 (send_encrypted_frame(sock, &tx, payload.data(), payload.size()) >= 0) &&
                 (recv_encrypted_frame(sock, &rx, &ack, 1) >= 0) &&
                 (ack == 1);
        }
        closesocket(sock);
        crypto_wipe(&tx, sizeof(tx));
        crypto_wipe(&rx, sizeof(rx));
        return ok;
    }

    static void OCR_ApplyScannedPayload(std::string &payload)
    {
        std::string psk, lan, wan;
        OCR_ParseQrPayload(payload, psk, lan, wan);

        if (!psk.empty()) {
            if (IsValidPsk(psk)) {
                OCR_SavePskToSd(psk);
            } else {
                WipeStringBuffer(psk);
                WipeStringBuffer(payload);
                OSD::Notify("Security: Scanned PSK invalid, discarded!", Color::Red);
                return;
            }
        }
        if (!lan.empty()) {
            std::string host;
            uint16_t port = 8888;
            SplitHostPort(lan, host, port, 8888);
            if (IsValidHost(host)) {
                s_serverLanHost = host;
                s_serverLanPort = port;
            }
        }
        if (!wan.empty()) {
            std::string host;
            uint16_t port = 8888;
            SplitHostPort(wan, host, port, 8888);
            if (IsValidHost(host)) {
                s_serverWanHost = host;
                s_serverWanPort = port;
            }
        }
        OCR_SaveConfig(s_serverLanHost + ":" + std::to_string(s_serverLanPort),
                       s_serverWanHost + ":" + std::to_string(s_serverWanPort));

        WipeStringBuffer(psk);
        WipeStringBuffer(payload);

        OSD::Notify("QR Code Scanned! Config Saved.", Color::Green);
        OSD::Notify("LAN: " + s_serverLanHost + ":" + std::to_string(s_serverLanPort), Color::Cyan);

        std::string devName;
        if (OCR_PingServerPairing(devName)) {
            OSD::Notify("Paired with server as " + devName + "!", Color::Green);
        } else {
            OSD::Notify("QR saved (server offline - will register on connect)", Color::Yellow);
        }
    }

    static void WaitKeysReleased(u32 mask)
    {
        if (mask == 0) return;
        for (int i = 0; i < 90 && !OCR_ShouldAbortForSleep(); ++i) {
            Controller::Update();
            if ((Controller::GetKeysDown(false) & mask) == 0) break;
            Sleep(Milliseconds(16));
        }
    }

    bool OCR_ScanQrCode(void)
    {
        if (OCR_ShouldAbortForSleep()) {
            return false;
        }
        bool wasPaused = Process::IsPaused();
        ScopedPausedOverlay pauseGuard(!wasPaused);
        if (!wasPaused) {
            Process::Pause();
            Sleep(Milliseconds(20));
        }

        Result res = camInit();
        if (R_FAILED(res)) {
            OSD::Notify("Camera Error: camInit failed", Color::Red);
            if (!wasPaused) Process::Play();
            return false;
        }

        CAMU_SetSize(SELECT_OUT1, SIZE_CTR_BOTTOM_LCD, CONTEXT_A);
        CAMU_SetOutputFormat(SELECT_OUT1, OUTPUT_RGB_565, CONTEXT_A);
        CAMU_SetFrameRate(SELECT_OUT1, FRAME_RATE_30);
        CAMU_SetNoiseFilter(SELECT_OUT1, true);
        CAMU_SetAutoExposure(SELECT_OUT1, true);
        CAMU_SetAutoWhiteBalance(SELECT_OUT1, true);
        CAMU_SetTrimming(PORT_CAM1, false);

        u32 bufSize = 0;
        CAMU_GetMaxBytes(&bufSize, 320, 240);
        CAMU_SetTransferBytes(PORT_CAM1, bufSize, 320, 240);

        CAMU_Activate(SELECT_OUT1);

        // 4KB page-aligned buffer from CTRPF heap for camera DMA reception
        u16 *camBuf = (u16 *)memalign(0x1000, 320 * 240 * sizeof(u16));
        if (!camBuf) {
            OSD::Notify("Camera Error: memalign failed", Color::Red);
            CAMU_Activate(SELECT_NONE);
            camExit();
            if (!wasPaused) Process::Play();
            return false;
        }

        struct quirc *q = quirc_new();
        struct quirc_code *code = (struct quirc_code *)malloc(sizeof(struct quirc_code));
        struct quirc_data *data = (struct quirc_data *)malloc(sizeof(struct quirc_data));
        if (!q || !code || !data || quirc_resize(q, 320, 240) < 0) {
            if (q) quirc_destroy(q);
            if (code) free(code);
            if (data) free(data);
            free(camBuf);
            CAMU_Activate(SELECT_NONE);
            camExit();
            if (!wasPaused) Process::Play();
            return false;
        }

        bool success = false;
        std::string scannedPayload;

        while (true) {
            if (OCR_ShouldAbortForSleep()) {
                break;
            }
            Controller::Update();
            if (Controller::IsKeyPressed(Key::B)) {
                break;
            }

            CAMU_ClearBuffer(PORT_CAM1);
            CAMU_StartCapture(PORT_CAM1);

            Handle camEvent = 0;
            Result rxRes = CAMU_SetReceiving(&camEvent, camBuf, PORT_CAM1, 320 * 240 * sizeof(u16), (s16)bufSize);
            if (R_SUCCEEDED(rxRes)) {
                Result waitRes = -1;
                for (int s = 0; s < 6; ++s) {
                    if (OCR_ShouldAbortForSleep()) break;
                    waitRes = svcWaitSynchronization(camEvent, 50000000ULL);
                    if (R_SUCCEEDED(waitRes)) break;
                }
                svcCloseHandle(camEvent);
                CAMU_StopCapture(PORT_CAM1);
                if (OCR_ShouldAbortForSleep()) {
                    break;
                }

                const Screen &topScreen = OSD::GetTopScreen();
                const Screen &botScreen = OSD::GetBottomScreen();

                // Draw instructions on Top Screen every frame for double buffering
                topScreen.DrawRect(0, 0, 400, 240, Color(15, 18, 25));
                topScreen.Draw("========================================", 20, 20, Color(0, 229, 255), Color(15, 18, 25));
                topScreen.Draw("     3DS OCR Server QR Code Scanner", 40, 42, Color::White, Color(15, 18, 25));
                topScreen.Draw("========================================", 20, 64, Color(0, 229, 255), Color(15, 18, 25));
                topScreen.Draw("Point outer camera at QR code on PC screen.", 20, 95, Color::Yellow, Color(15, 18, 25));
                topScreen.Draw("Hold 3DS steady ~25 cm from display.", 20, 118, Color::Silver, Color(15, 18, 25));
                topScreen.Draw("Align QR code inside green viewfinder brackets.", 20, 140, Color::Silver, Color(15, 18, 25));
                topScreen.Draw("Press [B] to Cancel", 130, 190, Color::Red, Color(15, 18, 25));

                if (R_SUCCEEDED(waitRes)) {
                    GSPGPU_InvalidateDataCache(camBuf, 320 * 240 * sizeof(u16));
                    int w, h;
                    uint8_t *gray = quirc_begin(q, &w, &h);

                    // Draw live video feed to bottom screen and feed grayscale to quirc
                    for (int y = 0; y < 240; ++y) {
                        for (int x = 0; x < 320; ++x) {
                            u16 px = camBuf[y * 320 + x];
                            u8 r = (px >> 11) & 0x1F; r = (r << 3) | (r >> 2);
                            u8 g = (px >> 5)  & 0x3F; g = (g << 2) | (g >> 4);
                            u8 b =  px        & 0x1F; b = (b << 3) | (b >> 2);
                            botScreen.DrawPixel(x, y, Color(r, g, b));
                            gray[y * 320 + x] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
                        }
                    }

                    // Draw green viewfinder reticle corners on bottom screen
                    Color reticleColor = Color(0, 255, 64);
                    botScreen.DrawRect(90, 50, 25, 3, reticleColor);
                    botScreen.DrawRect(90, 50, 3, 25, reticleColor);
                    botScreen.DrawRect(205, 50, 25, 3, reticleColor);
                    botScreen.DrawRect(227, 50, 3, 25, reticleColor);
                    botScreen.DrawRect(90, 187, 25, 3, reticleColor);
                    botScreen.DrawRect(90, 165, 3, 25, reticleColor);
                    botScreen.DrawRect(205, 187, 25, 3, reticleColor);
                    botScreen.DrawRect(227, 165, 3, 25, reticleColor);

                    quirc_end(q);

                    int count = quirc_count(q);
                    for (int i = 0; i < count; ++i) {
                        quirc_extract(q, i, code);
                        if (quirc_decode(code, data) == QUIRC_SUCCESS) {
                            scannedPayload = std::string((char *)data->payload, data->payload_len);
                            crypto_wipe(data->payload, sizeof(data->payload));
                            success = true;
                            break;
                        }
                    }
                } else {
                    botScreen.DrawRect(0, 0, 320, 240, Color(20, 20, 25));
                    botScreen.Draw("Initializing camera sensor...", 55, 110, Color::Yellow, Color(20, 20, 25));
                }

                if (OCR_ShouldAbortForSleep()) {
                    break;
                }
                // Swap buffers to display frame
                OSD::SwapBuffers();

                if (success) {
                    break;
                }
            } else {
                CAMU_StopCapture(PORT_CAM1);
                Sleep(Milliseconds(10));
            }
        }

        // Halt capture and clear DMA buffers before releasing memory
        CAMU_StopCapture(PORT_CAM1);
        CAMU_ClearBuffer(PORT_CAM1);
        CAMU_Activate(SELECT_NONE);
        camExit();
        quirc_destroy(q);
        free(code);
        free(data);
        crypto_wipe(camBuf, 320 * 240 * sizeof(u16));
        free(camBuf);

        if (!wasPaused) {
            WaitKeysReleased(Key::B);
            Process::Play();
        }

        if (success) {
            OCR_ApplyScannedPayload(scannedPayload);
            return true;
        }
        return false;
    }

    // =========================================================================
    // OCR Session Main Loop
    // =========================================================================

    static void DrawConnectionDialog(const std::string &title, const std::string &diag)
    {
        const Screen &bot = OSD::GetBottomScreen();
        // Dark background
        bot.DrawRect(0, 0, 320, 240, Color(20, 22, 28));

        // Red top banner
        bot.DrawRect(0, 0, 320, 22, Color(175, 35, 35));
        bot.Draw(title.c_str(), 10, 4, Color::White, Color(175, 35, 35));

        // Draw diagnostic message lines
        int y = 28;
        size_t start = 0;
        while (start < diag.length() && y < 185) {
            size_t end = diag.find('\n', start);
            if (end == std::string::npos) end = diag.length();
            std::string line = diag.substr(start, end - start);
            start = end + 1;
            if (!line.empty()) {
                Color c = Color::White;
                if (line.find("Warning:") != std::string::npos || line.find("Failed") != std::string::npos ||
                    line.find("ERR") != std::string::npos || line.find("failed") != std::string::npos) {
                    c = Color(255, 120, 120);
                } else if (line.find("3DS IP:") != std::string::npos) {
                    c = Color(0, 229, 255);
                } else if (line.find("Handshake") != std::string::npos) {
                    c = Color::Yellow;
                }
                bot.Draw(line.c_str(), 10, y, c, Color(20, 22, 28));
                y += 14;
            }
        }

        // Action controls footer
        bot.DrawRect(0, 192, 320, 48, Color(12, 14, 20));
        bot.DrawRect(0, 192, 320, 1, Color(60, 65, 80));
        bot.Draw("[Start] Scan QR Code (Pair with PC)", 10, 197, Color(0, 255, 128), Color(12, 14, 20));
        bot.Draw("[A] Retry Connection   [B] Cancel / Exit", 10, 217, Color::Yellow, Color(12, 14, 20));
    }

    struct OfflineBgState {
        OfflineOcr::LoadedModel *model{nullptr};
        const u8 *topRgb{nullptr};
        const u8 *botRgb{nullptr};
        std::vector<std::pair<int, OfflineOcr::TextBox>> queue;
        std::vector<OfflineOcr::OcrLine> *cachedLines{nullptr}; // array of 2
        Mutex cacheMutex;
        std::atomic<bool> pauseReq{false};
        std::atomic<bool> abortOp{false};
        std::atomic<bool> paused{false};
        std::atomic<bool> cancel{false};
        std::atomic<bool> done{false};
        std::atomic<bool> fullScreenDone[2];
        std::atomic<int> phase{0}; // 0=idle, 1=detecting, 2=scanning, 3=done
        std::atomic<int> activeScreen{0}; // 0=Top, 1=Bot
        std::atomic<int> progressCur{0};
        std::atomic<int> progressTotal{0};
        std::atomic<int> detectedLines{0};
        std::atomic<u32> scanElapsedMs{0};
        std::atomic<u32> detElapsedMs{0};
        uint64_t titleId{0};
        bool prewarmAnkiWeb{false};
        std::string profToast;
    };

    static void OfflineBgWorkerEntry(void *arg)
    {
        OfflineBgState *bg = (OfflineBgState *)arg;
        u64 scanStartTick = svcGetSystemTick();
        auto waitIfPaused = [&]() -> bool {
            if (bg->pauseReq.load(std::memory_order_acquire)) {
                bg->paused.store(true, std::memory_order_release);
                while (bg->pauseReq.load(std::memory_order_acquire) && !bg->cancel.load(std::memory_order_acquire)) {
                    Sleep(Milliseconds(10));
                }
                bg->paused.store(false, std::memory_order_release);
            }
            return !bg->cancel.load(std::memory_order_acquire);
        };

        OfflineOcr::LoadedDetModel detModel;
        OfflineOcr::DetScratch detScratch;
        std::string detErr;
        bool hasDet = OfflineOcr::LoadDetModel(OCR_OFFLINE_DET_PATH, detModel, detErr);

        auto detectScreen = [&](int scr, std::vector<OfflineOcr::TextBox> &boxes) -> bool {
            const u8 *rgb = (scr == SCREEN_ID_TOP) ? bg->topRgb : bg->botRgb;
            int w = (scr == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
            int h = (scr == SCREEN_ID_TOP) ? TOP_HEIGHT : BOT_HEIGHT;

            bg->activeScreen.store(scr, std::memory_order_release);
            bg->phase.store(1, std::memory_order_release);

            if (!hasDet) {
                OfflineOcr::DetectScreenTextLines(rgb, w, h, boxes);
            } else {
                bool detected = false;
                while (!bg->cancel.load(std::memory_order_acquire)) {
                    if (!waitIfPaused()) return false;
                    std::string rErr;
                    if (OfflineOcr::DetectScreenTextLinesDbNet(rgb, w, h, detModel, boxes, rErr, true, &bg->abortOp, 0, nullptr, &detScratch)) {
                        detected = true;
                        break;
                    }
                    if (bg->pauseReq.load(std::memory_order_acquire) && !bg->cancel.load(std::memory_order_acquire)) {
                        continue;
                    }
                    OfflineOcr::DetectScreenTextLines(rgb, w, h, boxes);
                    detected = true;
                    break;
                }
                if (!detected) return false;
            }
            return true;
        };

        auto recognizeScreen = [&](int scr, const std::vector<OfflineOcr::TextBox> &boxes) -> bool {
            const u8 *rgb = (scr == SCREEN_ID_TOP) ? bg->topRgb : bg->botRgb;
            int w = (scr == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
            int h = (scr == SCREEN_ID_TOP) ? TOP_HEIGHT : BOT_HEIGHT;

            bg->activeScreen.store(scr, std::memory_order_release);
            bg->progressTotal.store((int)boxes.size(), std::memory_order_release);
            bg->progressCur.store(0, std::memory_order_release);
            bg->phase.store(2, std::memory_order_release);

            std::vector<OfflineOcr::OcrLine> batchLines(boxes.size());
            std::vector<uint8_t> doneMask(boxes.size(), 0);

            while (!bg->cancel.load(std::memory_order_acquire)) {
                if (!waitIfPaused()) return false;
                std::string rErr;
                bool doneBatch = OfflineOcr::RunBoxesBatch(
                    rgb, w, h, boxes, *bg->model, batchLines, doneMask, rErr,
                    &bg->progressCur, &bg->abortOp, 0, nullptr);
                if (doneBatch) break;
                if (bg->pauseReq.load(std::memory_order_acquire) && !bg->cancel.load(std::memory_order_acquire)) {
                    continue;
                }
                break;
            }
            if (!bg->cancel.load(std::memory_order_acquire)) {
                // Full screen OCR complete for this screen: replace any pre-done spot/selection OCR results
                std::vector<OfflineOcr::OcrLine> fullLines;
                fullLines.reserve(boxes.size());
                for (size_t i = 0; i < boxes.size(); ++i) {
                    if (doneMask[i] && !batchLines[i].text.empty()) {
                        fullLines.push_back(std::move(batchLines[i]));
                    }
                }
                {
                    Lock lock(bg->cacheMutex);
                    bg->cachedLines[scr] = std::move(fullLines);
                    int tot = (int)(bg->cachedLines[0].size() + bg->cachedLines[1].size());
                    bg->detectedLines.store(tot, std::memory_order_release);
                }
                bg->fullScreenDone[scr].store(true, std::memory_order_release);
            }
            return true;
        };

        std::vector<OfflineOcr::TextBox> screenBoxes[2];
        std::string bgErr;
        bool detOk = detectScreen(SCREEN_ID_TOP, screenBoxes[0]) &&
                     detectScreen(SCREEN_ID_BOTTOM, screenBoxes[1]);
        // Release the 1.23 MB detection weight buffer and DBNet scratch pool before recognition allocates RecScratch
        detScratch.Reset();
        detModel.modelBuf.Clear();

        if (detOk && bg->model && !bg->model->loaded && !bg->cancel.load(std::memory_order_acquire)) {
            std::string mErr;
            if (!OfflineOcr::LoadModel(OCR_OFFLINE_MODEL_PATH, *bg->model, mErr, s_runtimeProfile == 1)) {
                bgErr = mErr.empty() ? "Model load failed" : mErr;
                detOk = false;
            }
        }

        if (detOk &&
            recognizeScreen(SCREEN_ID_TOP, screenBoxes[0]) &&
            recognizeScreen(SCREEN_ID_BOTTOM, screenBoxes[1]) &&
            !bg->cancel.load(std::memory_order_acquire)) {
            int tot = 0;
            {
                Lock lock(bg->cacheMutex);
                tot = (int)(bg->cachedLines[0].size() + bg->cachedLines[1].size());
            }
            bg->detectedLines.store(tot, std::memory_order_release);
            u32 elapsedMs = (u32)((svcGetSystemTick() - scanStartTick) / 268123ULL);
            bg->scanElapsedMs.store(elapsedMs, std::memory_order_release);
            char tbuf[64];
            snprintf(tbuf, sizeof(tbuf), "Full OCR: Complete (%.1fs)", (double)elapsedMs / 1000.0);
            bg->profToast = tbuf;

            bg->phase.store(3, std::memory_order_release);

            if (bg->prewarmAnkiWeb && !bg->cancel.load(std::memory_order_acquire) && !OCR_ShouldAbortForSleep()) {
                std::string netDiag;
                if (OCR_EnsureNetwork(netDiag) && !bg->cancel.load(std::memory_order_acquire)) {
                    OfflineAnki::UploadConfig ucfg;
                    ucfg.mode = s_ankiUploadMode;
                    ucfg.ankiUser = s_ankiUser;
                    ucfg.ankiPass = s_ankiPass;
                    ucfg.deckName = OfflineAnki::ResolveDeckName(bg->titleId, "3DS OCR");
                    OfflineAnki::PrewarmAnkiWeb(ucfg, &bg->cancel);
                }
            }
        } else if (!detOk && !bg->cancel.load(std::memory_order_acquire)) {
            bg->profToast = "Full OCR Error: " + (bgErr.empty() ? "Failed" : bgErr);
            bg->phase.store(3, std::memory_order_release);
        }
        bg->paused.store(true, std::memory_order_release);
        bg->done.store(true, std::memory_order_release);
    }

    void OCR_LaunchSession(bool furiganaMode)
    {
        if (OCR_ShouldAbortForSleep()) {
            return;
        }

        const bool offlineMode = OCR_IsOfflineModeEnabled();
        bool sdSnapMode = false;
        if (offlineMode) {
            // Allocate screen buffers dynamically for the session (popup buffer is allocated on-demand)
            if (!s_topBuffer.Alloc(0x07250000, TOP_FB_RGB_SIZE) ||
                !s_botBuffer.Alloc(0x072A0000, BOT_FB_RGB_SIZE)) {
                OSD::Notify("OCR Error: Failed to allocate memory", Color::Red);
                OCR_FreeSessionBuffers();
                return;
            }
        } else {
            // In online mode, prefer svcControlMemoryUnsafe so we never consume the 587 KiB newlib heap.
            // If RESLIMIT_COMMIT is exhausted (e.g. O3DS Pokemon Y), stream snapshots to SD instead.
            if (!s_topBuffer.AllocSvcOnly(0x07250000, TOP_FB_RGB_SIZE) ||
                !s_botBuffer.AllocSvcOnly(0x072A0000, BOT_FB_RGB_SIZE)) {
                s_topBuffer.Free();
                s_botBuffer.Free();
                if (File::Open(s_sdSnapFile[0], OCR_SD_SNAP_TOP_PATH, File::READ | File::WRITE | File::CREATE | File::TRUNCATE) == File::SUCCESS &&
                    File::Open(s_sdSnapFile[1], OCR_SD_SNAP_BOT_PATH, File::READ | File::WRITE | File::CREATE | File::TRUNCATE) == File::SUCCESS) {
                    sdSnapMode = true;
                } else {
                    OCR_CloseSdSnapshots();
                    if (!s_topBuffer.Alloc(0x07250000, TOP_FB_RGB_SIZE) ||
                        !s_botBuffer.Alloc(0x072A0000, BOT_FB_RGB_SIZE)) {
                        OSD::Notify("OCR Error: Failed to allocate memory", Color::Red);
                        OCR_FreeSessionBuffers();
                        return;
                    }
                }
            }
        }

        // 1. Pause game process
        ScopedPausedOverlay pauseGuard;
        struct ScopedCStickSession {
            ScopedCStickSession() { CTRPF_SessionIrrstBegin(); }
            ~ScopedCStickSession() { CTRPF_SessionIrrstEnd(); }
        } cstickGuard;
        Process::Pause();
        Sleep(Milliseconds(20));

        // Wait until trigger buttons are released
        const u32 triggerKeys = furiganaMode ? g_ocrKeys.furigana : g_ocrKeys.activation;
        while (triggerKeys != 0 && Controller::IsKeysDown(triggerKeys) && !OCR_ShouldAbortForSleep()) {
            Controller::Update();
            Sleep(Milliseconds(16));
        }
        if (OCR_ShouldAbortForSleep()) {
            OCR_FreeSessionBuffers();
            Process::Play();
            return;
        }

        // 2. Snapshot game screens
        const Screen &topScreen = OSD::GetTopScreen();
        const Screen &botScreen = OSD::GetBottomScreen();
        if (sdSnapMode) {
            if (!CaptureScreenToFile(topScreen, TOP_WIDTH, TOP_HEIGHT, s_sdSnapFile[0]) ||
                !CaptureScreenToFile(botScreen, BOT_WIDTH, BOT_HEIGHT, s_sdSnapFile[1])) {
                OSD::Notify("OCR Error: Failed to write screen snapshot", Color::Red);
                OCR_FreeSessionBuffers();
                Process::Play();
                return;
            }
        } else {
            CaptureScreen(topScreen, TOP_WIDTH, TOP_HEIGHT, s_top_rgb);
            CaptureScreen(botScreen, BOT_WIDTH, BOT_HEIGHT, s_bot_rgb);
        }

        if (offlineMode) {
            // Free any idle TLS session buffers before DBNet runs inside the 10 MiB plugin pool
            OfflineAnki::CloseIdleConnection();
        }
        OfflineDict::DictionaryEngine offlineDict;
        OfflineFont::FontPack offlineFont;
        OfflineOcr::LoadedModel offlineModel;
        bool localKanjiReady = false;
        int sock = -1;
        sha256_stream_t tx_stream, rx_stream;
        memset(&tx_stream, 0, sizeof(tx_stream));
        memset(&rx_stream, 0, sizeof(rx_stream));

        if (offlineMode) {
            std::string oErr;
            if (!OfflineOcr::CheckModelFile(OCR_OFFLINE_MODEL_PATH, &oErr) ||
                !offlineDict.Open(OCR_OFFLINE_JMDICT_PATH, OCR_OFFLINE_KANJI_PATH, oErr) ||
                !offlineFont.Open(OCR_OFFLINE_FONT_PATH, oErr)) {
                OSD::Notify("Offline assets missing in /luma/ocr_offline/", Color::Red);
                OCR_FreeSessionBuffers();
                Process::Play();
                return;
            }
            offlineDict.LoadUserDictsForTitle(OCR_OFFLINE_USER_DICT_DIR, Process::GetTitleID());
            localKanjiReady = true;
        } else {
            std::string kErr;
            if (offlineDict.OpenKanjiOnly(OCR_OFFLINE_KANJI_PATH, kErr) &&
                offlineFont.Open(OCR_OFFLINE_FONT_PATH, kErr)) {
                localKanjiReady = true;
            } else {
                offlineDict.Close();
                offlineFont.Close();
            }
            OCR_DiagLog("INIT tid=%016llX memType=%u n3ds=%d sdSnap=%d topSvc=%d botSvc=%d socSz=0x%lX socHeap=%d socBorrowed=%d localKanji=%d kErr=%s maxHeap=%zu",
                        (unsigned long long)Process::GetTitleID(),
                        (unsigned)*(const volatile u8 *)0x1FF80030,
                        OCR_IsNew3DS() ? 1 : 0,
                        sdSnapMode ? 1 : 0,
                        s_topBuffer.isSvc ? 1 : 0,
                        s_botBuffer.isSvc ? 1 : 0,
                        (unsigned long)s_socBufferSize,
                        s_socBufferIsHeap ? 1 : 0,
                        s_socBorrowed ? 1 : 0,
                        localKanjiReady ? 1 : 0,
                        kErr.c_str(),
                        OCR_ProbeMaxHeap());
        // Ensure server endpoints and PSK are configured on SD card
        OCR_LoadConfig();
        OCR_LoadAnkiCredentials(true);
        char testPsk[OCR_PSK_MAX_LEN];
        size_t pskLen = OCR_LoadPskFromSd(testPsk, sizeof(testPsk));
        crypto_wipe(testPsk, sizeof(testPsk));

        if ((s_serverLanHost.empty() && s_serverWanHost.empty()) || pskLen == 0) {
            OSD::Notify("OCR Not Paired! Opening QR Scanner...", Color::Yellow);
            if (OCR_ScanQrCode()) {
                if (OCR_ShouldAbortForSleep()) {
                    OCR_FreeSessionBuffers();
                    WaitKeysReleased(Key::B);
                    Process::Play();
                    return;
                }
                for (int b = 0; b < 2; ++b) {
                    RestoreRect(OSD::GetTopScreen(), 0, 0, TOP_WIDTH, 240, s_top_rgb, TOP_WIDTH, 240);
                    RestoreRect(OSD::GetBottomScreen(), 0, 0, BOT_WIDTH, 240, s_bot_rgb, BOT_WIDTH, 240);
                    OSD::SwapBuffers();
                }
            } else {
                OCR_FreeSessionBuffers();
                Process::Play();
                return;
            }
        }

        // 3. Connect TCP socket & mutual X25519 ECDH + SHA256-CTR + HMAC handshake
        auto CancelToGameplay = [&](void) {
            s_userCancelEnabled = false;
            if (sock >= 0) {
                closesocket(sock);
                sock = -1;
            }
            if (!OCR_ShouldAbortForSleep()) {
                for (int b = 0; b < 2; ++b) {
                    RestoreRect(OSD::GetBottomScreen(), 0, 224, 320, 16, s_bot_rgb, BOT_WIDTH, 240);
                    OSD::SwapBuffers();
                }
            }
            OCR_FreeSessionBuffers();
            WaitKeysReleased(g_ocrKeys.exitSession | Key::B);
            Process::Play();
        };

        while (true) {
            if (OCR_ShouldAbortForSleep()) {
                OCR_FreeSessionBuffers();
                Process::Play();
                return;
            }

            // Display "Connecting..." status bar on bottom screen on both buffers
            for (int b = 0; b < 2; ++b) {
                const Screen &top = OSD::GetTopScreen();
                const Screen &bot = OSD::GetBottomScreen();
                RestoreRect(top, 0, 0, TOP_WIDTH, 240, s_top_rgb, TOP_WIDTH, 240);
                RestoreRect(bot, 0, 0, BOT_WIDTH, 240, s_bot_rgb, BOT_WIDTH, 240);
                bot.DrawRect(0, 224, 320, 16, Color(20, 20, 30));
                bot.Draw("Connecting to OCR Server... [B] Cancel", 10, 227, Color(255, 230, 0), Color::Black);
                OSD::SwapBuffers();
            }

            s_userCancelled = false;
            s_userCancelEnabled = true;
            std::string diag;
            sock = OCR_ConnectServer(&diag);
            if (s_userCancelled || OCR_ShouldAbortForSleep()) {
                CancelToGameplay();
                return;
            }

            bool handshakeOk = false;
            if (sock >= 0) {
                handshakeOk = OCR_PerformHandshake(sock, &tx_stream, &rx_stream);
                if (!handshakeOk) {
                    closesocket(sock);
                    sock = -1;
                    diag += "Handshake Failed: Invalid PSK or mismatch.\n";
                }
                if (s_userCancelled || OCR_ShouldAbortForSleep()) {
                    CancelToGameplay();
                    return;
                }
            }
            s_userCancelEnabled = false;

            if (sock >= 0 && handshakeOk) {
                // Connected and authenticated successfully!
                break;
            }

            // Connection or Handshake Failed: Show interactive failure screen
            bool retry = false;
            while (true) {
                if (OCR_ShouldAbortForSleep()) {
                    OCR_FreeSessionBuffers();
                    WaitKeysReleased(Key::B);
                    Process::Play();
                    return;
                }
                Controller::Update();
                u32 kDown = Controller::GetKeysDown();

                if (kDown & Key::Start) {
                    if (OCR_ScanQrCode()) {
                        OCR_LoadConfig();
                        retry = true;
                        break;
                    }
                    if (OCR_ShouldAbortForSleep()) {
                        OCR_FreeSessionBuffers();
                        Process::Play();
                        return;
                    }
                } else if (kDown & Key::A) {
                    OCR_LoadConfig();
                    retry = true;
                    break;
                } else if (kDown & Key::B) {
                    for (int b = 0; b < 2; ++b) {
                        RestoreRect(OSD::GetBottomScreen(), 0, 0, BOT_WIDTH, 240, s_bot_rgb, BOT_WIDTH, 240);
                        OSD::SwapBuffers();
                    }
                    OCR_FreeSessionBuffers();
                    WaitKeysReleased(Key::B);
                    Process::Play();
                    return;
                }

                // Render failure screen on bottom screen
                const Screen &top = OSD::GetTopScreen();
                RestoreRect(top, 0, 0, TOP_WIDTH, 240, s_top_rgb, TOP_WIDTH, 240);
                DrawConnectionDialog("OCR Server Connection Failed", diag);
                OSD::SwapBuffers();
                Sleep(Milliseconds(16));
            }

            if (!retry) {
                OCR_FreeSessionBuffers();
                Process::Play();
                return;
            }
        }

        // Update status: Uploading screen capture
        for (int b = 0; b < 2; ++b) {
            const Screen &bot = OSD::GetBottomScreen();
            bot.DrawRect(0, 224, 320, 16, Color(20, 20, 30));
            bot.Draw("Uploading Screen Capture... [B] Cancel", 10, 227, Color(0, 229, 255), Color::Black);
            OSD::SwapBuffers();
        }

        // 4. Send Active Title ID (8 bytes) + Encrypted Screen Framebuffers
        s_userCancelled = false;
        s_userCancelEnabled = true;
        u64 titleId = Process::GetTitleID();
        uint8_t titleIdBuf[8];
        store_be64(titleIdBuf, titleId);
        if (send_encrypted_frame(sock, &tx_stream, titleIdBuf, sizeof(titleIdBuf)) < 0 ||
            (sdSnapMode
                ? (send_encrypted_frame_from_file(sock, &tx_stream, s_sdSnapFile[0], TOP_FB_RGB_SIZE) < 0 ||
                   send_encrypted_frame_from_file(sock, &tx_stream, s_sdSnapFile[1], BOT_FB_RGB_SIZE) < 0)
                : (send_encrypted_frame(sock, &tx_stream, s_top_rgb, TOP_FB_RGB_SIZE) < 0 ||
                   send_encrypted_frame(sock, &tx_stream, s_bot_rgb, BOT_FB_RGB_SIZE) < 0)) ||
            s_userCancelled) {
            if (!s_userCancelled && !OCR_ShouldAbortForSleep()) {
                OSD::Notify("OCR Error: Screen upload failed", Color::Red);
            }
            CancelToGameplay();
            return;
        }

        // Send active key labels packet so server popup footer displays current keybindings
        uint8_t keyLabelsPkt[5] = {
            CMD_SET_KEY_LABELS,
            OCR_KeyToCharCode(g_ocrKeys.lookup),
            OCR_KeyToCharCode(g_ocrKeys.modeToggle),
            OCR_KeyToCharCode(g_ocrKeys.addAnki),
            OCR_KeyToCharCode(g_ocrKeys.switchScreen)
        };
        send_encrypted_frame(sock, &tx_stream, keyLabelsPkt, sizeof(keyLabelsPkt));

        // Advertise client-side POPUP_BUNDLE (bit 0) + SCREEN_BUNDLE (bit 1) capability
        uint8_t capsPkt[5] = { CMD_SET_CLIENT_CAPS, 0, 3, 0, 1 };
        send_encrypted_frame(sock, &tx_stream, capsPkt, sizeof(capsPkt));
        if (!s_userCancelled && furiganaMode) {
            uint8_t furiPkt[5] = { CMD_REQUEST_FURIGANA, 0, 0, 0, 0 };
            send_encrypted_frame(sock, &tx_stream, furiPkt, sizeof(furiPkt));
        }

        // Send per-user AnkiWeb credentials if configured on SD card
        if (!s_userCancelled && !s_ankiUser.empty() && !s_ankiPass.empty()) {
            OCR_SendAnkiCredentials(sock, &tx_stream);
        }

        // Send 3DS console identity so server records/updates this device
        if (!s_userCancelled) {
            OCR_SendDeviceInfo(sock, &tx_stream);
        }
        s_userCancelEnabled = false;
        if (s_userCancelled) {
            CancelToGameplay();
            return;
        }

        // Clear status bar region on both buffers
        for (int b = 0; b < 2; ++b) {
            RestoreRect(OSD::GetBottomScreen(), 0, 224, 320, 16, s_bot_rgb, BOT_WIDTH, 240);
            OSD::SwapBuffers();
        }
        } // end online connect & upload

        // 5. Initialize Interactive Session State & Double-Buffering
        int curScreen = SCREEN_ID_TOP;
        int curX = 200, curY = 120;
        bool cursorVisible = !furiganaMode;
        bool translateMode = false;
        bool hasPopup = false;
        int popupTargetScreen = SCREEN_ID_BOTTOM;
        bool hasKanjiWindow = false;
        bool kanjiWindowIsLocal = false;
        int kanjiTargetScreen = SCREEN_ID_TOP;
        s_kanjiScrollY = 0;
        s_kanjiMaxScrollY = 0;
        PopupBundle popupBundle;
        ScreenBundle screenBundles[2];
        CachedPopupState cachedPopup;
        std::vector<OfflineOcr::OcrLine> cachedOfflineLines[2];
        std::vector<FuriganaItem> furiganaItems[2];
        bool furiganaDirty[2][2] = {{false, false}, {false, false}};
        bool furiganaNeedClean[2][2] = {{false, false}, {false, false}};
        bool furiganaBuilt[2] = {false, false};
        bool furiganaRecv[2] = {false, false};
        static constexpr u32 kTtsRingHalfSamples = 8192;
        static constexpr u32 kTtsRingTotalSamples = kTtsRingHalfSamples * 2;
        static constexpr u32 kTtsRingBytes = kTtsRingTotalSamples * 2;
        static constexpr u64 kTtsArm11Clock = 268111856ULL;
        static const int kImaStepTable[89] = {
            7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
            19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
            50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
            130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
            337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
            876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
            2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
            5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
            15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
        };
        static const int kImaIndexTable[16] = {
            -1, -1, -1, -1, 2, 4, 6, 8,
            -1, -1, -1, -1, 2, 4, 6, 8,
        };
        bool ttsCsndInited = false;
        int ttsCsndChn = -1;
        u8 *ttsRingBuf = nullptr;
        u32 ttsRingPhysAddr = 0;
        int ttsRingBufKind = 0; // 0=none, 1=heap (memalign/free), 2=svc (MEMOP_ALLOC_LINEAR)
        std::vector<u8> ttsAdpcmData;
        u32 ttsTotalNibbles = 0;
        u32 ttsNibblePos = 0;
        s32 ttsAdpcmPred = 0;
        s32 ttsAdpcmIdx = 0;
        bool ttsFirstSamplePending = false;
        bool ttsStreaming = false;
        u32 ttsSampleRate = 24000;
        u32 ttsTotalSamples = 0;
        u64 ttsPlayStartTick = 0;
        u64 ttsFilledHalves = 0;
        auto FlushTtsRange = [&](u32 startVa, u32 len) {
            if (len == 0) return;
            if (R_FAILED(svcFlushProcessDataCache(CUR_PROCESS_HANDLE, startVa, len))) {
                u32 endVa = startVa + len;
                for (u32 cur = startVa; cur < endVa; ) {
                    u32 nextPage = (cur & ~0xFFFu) + 0x1000u;
                    u32 chunk = (nextPage < endVa) ? (nextPage - cur) : (endVa - cur);
                    svcFlushProcessDataCache(CUR_PROCESS_HANDLE, cur, chunk);
                    cur += chunk;
                }
            }
        };
        auto EnsureTtsRingBuf = [&](void) -> bool {
            if (ttsRingBuf != nullptr) return true;
            u8 *heapBuf = (u8 *)memalign(0x1000, kTtsRingBytes);
            if (heapBuf != nullptr) {
                u32 basePa = svcConvertVAToPA(heapBuf, false);
                bool contiguous = (basePa != 0);
                if (contiguous) {
                    u32 startVa = (u32)heapBuf;
                    u32 endVa = startVa + kTtsRingBytes - 1;
                    for (u32 pageVa = (startVa & ~0xFFFu) + 0x1000u; pageVa <= endVa; pageVa += 0x1000u) {
                        u32 expectedPa = basePa + (pageVa - startVa);
                        if (svcConvertVAToPA((const void *)pageVa, false) != expectedPa) {
                            contiguous = false;
                            break;
                        }
                    }
                }
                if (contiguous) {
                    ttsRingBuf = heapBuf;
                    ttsRingPhysAddr = basePa;
                    ttsRingBufKind = 1;
                    return true;
                }
                free(heapBuf);
            }
            u32 outAddr = 0;
            Result ar = svcControlMemoryUnsafe(&outAddr, 0, kTtsRingBytes,
                (MemOp)(MEMOP_REGION_APP | MEMOP_ALLOC_LINEAR), (MemPerm)(MEMPERM_READ | MEMPERM_WRITE));
            if (R_FAILED(ar) || outAddr == 0) {
                return false;
            }
            u32 pa = svcConvertVAToPA((const void *)outAddr, false);
            if (pa == 0) {
                u32 dummy = 0;
                svcControlMemoryUnsafe(&dummy, outAddr, kTtsRingBytes, MEMOP_FREE, (MemPerm)0);
                return false;
            }
            ttsRingBuf = (u8 *)outAddr;
            ttsRingPhysAddr = pa;
            ttsRingBufKind = 2;
            return true;
        };
        auto DecodeTtsSamples = [&](s16 *dst, u32 count) {
            u32 i = 0;
            if (ttsFirstSamplePending && i < count) {
                dst[i++] = (s16)ttsAdpcmPred;
                ttsFirstSamplePending = false;
            }
            while (i < count) {
                if (ttsNibblePos >= ttsTotalNibbles) {
                    dst[i++] = 0;
                    continue;
                }
                u8 byteVal = ttsAdpcmData[ttsNibblePos >> 1];
                u8 nib = ((ttsNibblePos & 1u) == 0) ? (byteVal & 0x0Fu) : ((byteVal >> 4) & 0x0Fu);
                ttsNibblePos++;
                int step = kImaStepTable[ttsAdpcmIdx];
                int vpdiff = step >> 3;
                if (nib & 4) vpdiff += step;
                if (nib & 2) vpdiff += step >> 1;
                if (nib & 1) vpdiff += step >> 2;
                if (nib & 8) ttsAdpcmPred -= vpdiff;
                else ttsAdpcmPred += vpdiff;
                if (ttsAdpcmPred > 32767) ttsAdpcmPred = 32767;
                else if (ttsAdpcmPred < -32768) ttsAdpcmPred = -32768;
                ttsAdpcmIdx += kImaIndexTable[nib];
                if (ttsAdpcmIdx < 0) ttsAdpcmIdx = 0;
                else if (ttsAdpcmIdx > 88) ttsAdpcmIdx = 88;
                dst[i++] = (s16)ttsAdpcmPred;
            }
        };
        auto StopAndClearTtsAudio = [&](void) {
            if (ttsCsndInited && ttsCsndChn >= 0) {
                CSND_SetPlayStateR(ttsCsndChn, 0);
                csndExecCmds(true);
            }
            ttsStreaming = false;
            ttsAdpcmData.clear();
            ttsTotalNibbles = 0;
            ttsNibblePos = 0;
            ttsTotalSamples = 0;
            ttsFilledHalves = 0;
            ttsFirstSamplePending = false;
        };
        auto PumpTtsAudio = [&](void) {
            if (!ttsStreaming || !ttsCsndInited || ttsRingBuf == nullptr || ttsSampleRate == 0) return;
            u64 elapsedSamples = ((svcGetSystemTick() - ttsPlayStartTick) * (u64)ttsSampleRate) / kTtsArm11Clock;
            if (elapsedSamples >= (u64)ttsTotalSamples + 1024ULL) {
                StopAndClearTtsAudio();
                return;
            }
            u64 playHalfIdx = elapsedSamples / kTtsRingHalfSamples;
            while (ttsFilledHalves < playHalfIdx + 2) {
                u32 slot = (u32)(ttsFilledHalves & 1ULL);
                s16 *dst = (s16 *)(ttsRingBuf + slot * (kTtsRingHalfSamples * 2));
                DecodeTtsSamples(dst, kTtsRingHalfSamples);
                FlushTtsRange((u32)dst, kTtsRingHalfSamples * 2);
                ttsFilledHalves++;
            }
        };
        auto ShutdownTtsCsnd = [&](void) {
            StopAndClearTtsAudio();
            if (ttsRingBuf != nullptr) {
                if (ttsRingBufKind == 1) {
                    free(ttsRingBuf);
                } else if (ttsRingBufKind == 2) {
                    u32 dummy = 0;
                    svcControlMemoryUnsafe(&dummy, (u32)ttsRingBuf, kTtsRingBytes, MEMOP_FREE, (MemPerm)0);
                }
                ttsRingBuf = nullptr;
                ttsRingPhysAddr = 0;
                ttsRingBufKind = 0;
            }
            if (ttsCsndInited) {
                csndExit();
                ttsCsndInited = false;
                ttsCsndChn = -1;
            }
        };
        std::vector<OfflineKanjiHotspot> offlineKanjiHotspots;
        OfflineDict::KanjiDetails activeOfflineKanji;
        bool popupDirty[2] = {false, false};
        bool kanjiDirty[2] = {false, false};
        int dpadHoldTicks = 0;
        SelBoxState selbox;

        BufferState bufStates[2];
        int activeBuf = 0;
        std::string bgToastText = (!offlineMode && furiganaMode) ? "Scanning for furigana..." : "";
        Color bgToastColor(0, 229, 255);
        bool bgDoneBannerStarted = false;
        u64 bgDoneTick = 0;

        auto getScreenRgb = [&](int scr) -> const u8* {
            return (scr == SCREEN_ID_TOP) ? s_top_rgb : s_bot_rgb;
        };

        auto isClientBundlePopup = [&](void) -> bool {
            return cachedPopup.active || popupBundle.active;
        };

        auto PresentFrame = [&](void) {
            // 1. Restore dirty areas on THIS buffer
            bool bundleActive = isClientBundlePopup();
            bool cursorWasOnBundle = (hasPopup && bundleActive && bufStates[activeBuf].hasCursor && bufStates[activeBuf].curScreen == popupTargetScreen);
            bool selWasOnBundle = (hasPopup && bundleActive && bufStates[activeBuf].hasSelBox && bufStates[activeBuf].selbox.screenId == popupTargetScreen);
            bool cursorWasOnKanji = (hasKanjiWindow && kanjiWindowIsLocal && bufStates[activeBuf].hasCursor && bufStates[activeBuf].curScreen == kanjiTargetScreen);
            bool selWasOnKanji = (hasKanjiWindow && kanjiWindowIsLocal && bufStates[activeBuf].hasSelBox && bufStates[activeBuf].selbox.screenId == kanjiTargetScreen);
            if (bufStates[activeBuf].hasCursor) {
                if (bufStates[activeBuf].hasCursorBg) {
                    RestoreCursorBg(bufStates[activeBuf].curScreen,
                                    bufStates[activeBuf].curX,
                                    bufStates[activeBuf].curY,
                                    bufStates[activeBuf].cursorBg);
                    bufStates[activeBuf].hasCursorBg = false;
                } else {
                    RestoreCursorArea(bufStates[activeBuf].curScreen,
                                      bufStates[activeBuf].curX,
                                      bufStates[activeBuf].curY,
                                      hasPopup, popupTargetScreen,
                                      hasKanjiWindow, kanjiTargetScreen);
                }
                bufStates[activeBuf].hasCursor = false;
            }
            if (bufStates[activeBuf].hasSelBox) {
                RestoreSelBoxArea(bufStates[activeBuf].selbox, hasPopup, popupTargetScreen,
                                  hasKanjiWindow, kanjiTargetScreen);
                bufStates[activeBuf].hasSelBox = false;
            }
            if (bufStates[activeBuf].hasBgToast) {
                if (!(hasPopup && popupTargetScreen == SCREEN_ID_BOTTOM) &&
                    !(hasKanjiWindow && kanjiTargetScreen == SCREEN_ID_BOTTOM)) {
                    RestoreRect(OSD::GetBottomScreen(), 0, 224, 320, 16, s_bot_rgb, BOT_WIDTH, 240);
                    if (furiganaMode) furiganaDirty[activeBuf][SCREEN_ID_BOTTOM] = true;
                }
                bufStates[activeBuf].hasBgToast = false;
            }
            if (furiganaMode) {
                for (int s = 0; s < 2; ++s) {
                    bool covered = (hasPopup && popupTargetScreen == s) || (hasKanjiWindow && kanjiTargetScreen == s);
                    if (!covered && furiganaNeedClean[activeBuf][s]) {
                        const Screen &scr = (s == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
                        int scrW = (s == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                        RestoreRect(scr, 0, 0, scrW, 240, getScreenRgb(s), scrW, 240);
                        furiganaNeedClean[activeBuf][s] = false;
                        furiganaDirty[activeBuf][s] = true;
                        if (bufStates[activeBuf].hasCursor && bufStates[activeBuf].curScreen == s) {
                            bufStates[activeBuf].hasCursor = false;
                        }
                    }
                    if (furiganaDirty[activeBuf][s] && !covered) {
                        DrawFuriganaOverlay(s, furiganaItems[s]);
                        furiganaDirty[activeBuf][s] = false;
                    }
                }
            }
            if (hasPopup && bundleActive && (popupDirty[activeBuf] || cursorWasOnBundle || selWasOnBundle)) {
                DrawActivePopup(popupTargetScreen, popupBundle);
                popupDirty[activeBuf] = false;
            }
            if (hasKanjiWindow && kanjiWindowIsLocal && (kanjiDirty[activeBuf] || cursorWasOnKanji || selWasOnKanji)) {
                int kh = DrawOfflineKanjiToScreen(kanjiTargetScreen, activeOfflineKanji, offlineFont, s_kanjiScrollY, offlineKanjiHotspots);
                s_kanjiMaxScrollY = std::max(0, kh - (POPUP_HEIGHT - 24));
                kanjiDirty[activeBuf] = false;
            }

            // 2. Draw non-blocking full-OCR status toast if bottom screen is unobstructed
            if (!bgToastText.empty() &&
                !(hasPopup && popupTargetScreen == SCREEN_ID_BOTTOM) &&
                !(hasKanjiWindow && kanjiTargetScreen == SCREEN_ID_BOTTOM)) {
                const Screen &bot = OSD::GetBottomScreen();
                bot.DrawRect(0, 224, 320, 16, Color(20, 20, 30));
                bot.Draw(bgToastText, 10, 227, bgToastColor, Color::Black);
                bufStates[activeBuf].hasBgToast = true;
            }

            // 3. Draw active selbox on THIS buffer
            if (selbox.active) {
                SelBoxState sbCopy = selbox;
                DrawSelBox(sbCopy);
                bufStates[activeBuf].hasSelBox = true;
                bufStates[activeBuf].selbox = sbCopy;
            }

            // 3. Draw cursor on THIS buffer
            if (cursorVisible) {
                if (sdSnapMode || furiganaMode) {
                    SaveCursorBg(curScreen, curX, curY, bufStates[activeBuf].cursorBg);
                    bufStates[activeBuf].hasCursorBg = true;
                }
                DrawCursor(curScreen, curX, curY, translateMode, selbox.active);
                bufStates[activeBuf].hasCursor = true;
                bufStates[activeBuf].curScreen = curScreen;
                bufStates[activeBuf].curX = curX;
                bufStates[activeBuf].curY = curY;
            }

            // 4. Swap buffers and advance buffer index
            OSD::SwapBuffers();
            activeBuf = 1 - activeBuf;
        };

        auto SyncBothBuffers = [&](void) {
            for (int b = 0; b < 2; ++b) {
                PresentFrame();
            }
        };

        auto RedrawBundlePopup = [&](void) {
            popupDirty[0] = true;
            popupDirty[1] = true;
            SyncBothBuffers();
        };

        auto RedrawLocalKanjiWindow = [&](void) {
            kanjiDirty[0] = true;
            kanjiDirty[1] = true;
            SyncBothBuffers();
        };

        auto DismissKanjiWindow = [&](void) {
            if (hasKanjiWindow) {
                hasKanjiWindow = false;
                kanjiWindowIsLocal = false;
                kanjiDirty[0] = false;
                kanjiDirty[1] = false;
                activeOfflineKanji = OfflineDict::KanjiDetails();
                offlineKanjiHotspots.clear();
                OCR_FreeKanjiBuffer();
                if (furiganaMode && kanjiTargetScreen >= 0 && kanjiTargetScreen < 2) {
                    furiganaDirty[0][kanjiTargetScreen] = true;
                    furiganaDirty[1][kanjiTargetScreen] = true;
                }
                for (int b = 0; b < 2; ++b) {
                    const Screen &scr = (kanjiTargetScreen == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
                    int scrW = (kanjiTargetScreen == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                    RestoreRect(scr, 0, 0, scrW, 240, getScreenRgb(kanjiTargetScreen), scrW, 240);
                    PresentFrame();
                }
            }
        };

        bool serverDisconnected = false;
        auto ShowOfflineStatus = [&](const char *msg) {
            if (cachedPopup.active) {
                cachedPopup.statusBanner = msg;
                cachedPopup.statusLevel = 2;
                RedrawBundlePopup();
            } else if (popupBundle.active) {
                popupBundle.statusBanner = msg;
                popupBundle.statusLevel = 2;
                RedrawBundlePopup();
            }
        };
        auto MarkDisconnected = [&](bool showBanner = false) {
            if (sock >= 0) {
                s_activeSessionSock = -1;
                s_activeSessionTx = nullptr;
                closesocket(sock);
                sock = -1;
            }
            if (!serverDisconnected) {
                serverDisconnected = true;
                if (!OCR_ShouldAbortForSleep()) {
                    ShowOfflineStatus("Server disconnected (cached lookups still work)");
                }
            } else if (showBanner && !OCR_ShouldAbortForSleep()) {
                ShowOfflineStatus("Offline: server unavailable");
            }
        };
        auto TryReconnectSession = [&](void) -> bool {
            if (OCR_ShouldAbortForSleep()) return false;
            if (sock >= 0) return true;

            bool drewBottomBar = false;
            if (cachedPopup.active || popupBundle.active) {
                ShowOfflineStatus("Reconnecting to OCR server...");
            } else if (!hasPopup) {
                for (int b = 0; b < 2; ++b) {
                    const Screen &bot = OSD::GetBottomScreen();
                    bot.DrawRect(0, 224, 320, 16, Color(20, 20, 30));
                    bot.Draw("Reconnecting to OCR Server... [B] Cancel", 10, 227, Color(255, 230, 0), Color::Black);
                    OSD::SwapBuffers();
                }
                drewBottomBar = true;
            }

            auto RestoreBottomBarIfNeeded = [&](void) {
                if (drewBottomBar && !OCR_ShouldAbortForSleep()) {
                    for (int b = 0; b < 2; ++b) {
                        RestoreRect(OSD::GetBottomScreen(), 0, 224, 320, 16, s_bot_rgb, BOT_WIDTH, 240);
                        PresentFrame();
                    }
                }
            };

            s_userCancelled = false;
            s_userCancelEnabled = true;
            std::string diag;
            int newSock = OCR_ConnectServer(&diag);
            if (s_userCancelled || OCR_ShouldAbortForSleep() || newSock < 0) {
                s_userCancelEnabled = false;
                if (newSock >= 0) closesocket(newSock);
                RestoreBottomBarIfNeeded();
                if (!s_userCancelled) ShowOfflineStatus("Offline: reconnect failed");
                return false;
            }

            sha256_stream_t newTx, newRx;
            if (!OCR_PerformHandshake(newSock, &newTx, &newRx) || s_userCancelled) {
                s_userCancelEnabled = false;
                closesocket(newSock);
                crypto_wipe(&newTx, sizeof(newTx));
                crypto_wipe(&newRx, sizeof(newRx));
                RestoreBottomBarIfNeeded();
                if (!s_userCancelled) ShowOfflineStatus("Offline: handshake failed");
                return false;
            }

            u64 reTitleId = Process::GetTitleID();
            uint8_t reTitleBuf[8];
            store_be64(reTitleBuf, reTitleId);
            uint8_t reKeyLabels[5] = {
                CMD_SET_KEY_LABELS,
                OCR_KeyToCharCode(g_ocrKeys.lookup),
                OCR_KeyToCharCode(g_ocrKeys.modeToggle),
                OCR_KeyToCharCode(g_ocrKeys.addAnki),
                OCR_KeyToCharCode(g_ocrKeys.switchScreen)
            };
            uint8_t reCaps[5] = { CMD_SET_CLIENT_CAPS, 0, 3, 0, 1 };

            bool uploadOk =
                send_encrypted_frame(newSock, &newTx, reTitleBuf, sizeof(reTitleBuf)) >= 0 &&
                (sdSnapMode
                    ? (send_encrypted_frame_from_file(newSock, &newTx, s_sdSnapFile[0], TOP_FB_RGB_SIZE) >= 0 &&
                       send_encrypted_frame_from_file(newSock, &newTx, s_sdSnapFile[1], BOT_FB_RGB_SIZE) >= 0)
                    : (send_encrypted_frame(newSock, &newTx, s_top_rgb, TOP_FB_RGB_SIZE) >= 0 &&
                       send_encrypted_frame(newSock, &newTx, s_bot_rgb, BOT_FB_RGB_SIZE) >= 0)) &&
                send_encrypted_frame(newSock, &newTx, reKeyLabels, sizeof(reKeyLabels)) >= 0 &&
                send_encrypted_frame(newSock, &newTx, reCaps, sizeof(reCaps)) >= 0;

            if (uploadOk && !s_ankiUser.empty() && !s_ankiPass.empty()) {
                if (!OCR_SendAnkiCredentials(newSock, &newTx)) uploadOk = false;
            }
            if (uploadOk) {
                if (!OCR_SendDeviceInfo(newSock, &newTx)) uploadOk = false;
            }
            if (uploadOk && translateMode) {
                uint8_t modePacket[5] = { CMD_SET_MODE, 1, 0, 0, 0 };
                if (send_encrypted_frame(newSock, &newTx, modePacket, sizeof(modePacket)) < 0) uploadOk = false;
            }

            if (!uploadOk || s_userCancelled || OCR_ShouldAbortForSleep()) {
                s_userCancelEnabled = false;
                closesocket(newSock);
                crypto_wipe(&newTx, sizeof(newTx));
                crypto_wipe(&newRx, sizeof(newRx));
                RestoreBottomBarIfNeeded();
                if (!s_userCancelled) ShowOfflineStatus("Offline: reconnect upload failed");
                return false;
            }
            s_userCancelEnabled = false;

            crypto_wipe(&tx_stream, sizeof(tx_stream));
            crypto_wipe(&rx_stream, sizeof(rx_stream));
            tx_stream = newTx;
            rx_stream = newRx;
            crypto_wipe(&newTx, sizeof(newTx));
            crypto_wipe(&newRx, sizeof(newRx));
            sock = newSock;
            s_activeSessionSock = sock;
            s_activeSessionTx = &tx_stream;
            serverDisconnected = false;

            RestoreBottomBarIfNeeded();
            ShowOfflineStatus("Reconnected to OCR server!");
            return true;
        };

        auto SendSessionPacket = [&](const void *buf, size_t len, bool showBannerOnOffline = true) -> bool {
            if (OCR_ShouldAbortForSleep()) return false;
            if (sock < 0) {
                if (!TryReconnectSession()) {
                    if (showBannerOnOffline && !OCR_ShouldAbortForSleep()) {
                        ShowOfflineStatus("Offline: server unavailable");
                    }
                    return false;
                }
            }
            if (send_encrypted_frame(sock, &tx_stream, buf, len) < 0) {
                MarkDisconnected(false);
                if (!OCR_ShouldAbortForSleep() && TryReconnectSession()) {
                    if (send_encrypted_frame(sock, &tx_stream, buf, len) >= 0) {
                        return true;
                    }
                    MarkDisconnected(showBannerOnOffline);
                } else if (showBannerOnOffline && !OCR_ShouldAbortForSleep()) {
                    ShowOfflineStatus("Offline: server unavailable");
                }
                return false;
            }
            return true;
        };

        // Send a CMD_LOOKUP_KANJI packet for a given codepoint (plain, no scroll encoding).
        auto SendKanjiLookup = [&](uint32_t kanjiCp) -> bool {
            uint8_t targetKanjiScr = (popupTargetScreen == SCREEN_ID_TOP) ? SCREEN_ID_BOTTOM : SCREEN_ID_TOP;
            uint8_t scrCode = (targetKanjiScr == SCREEN_ID_TOP) ? 1 : 2;
            uint8_t kanjiPacket[5];
            kanjiPacket[0] = CMD_LOOKUP_KANJI;
            kanjiPacket[1] = scrCode;
            kanjiPacket[2] = (uint8_t)((kanjiCp >> 16) & 0xFF);
            uint16_t cpL = htons((uint16_t)(kanjiCp & 0xFFFF));
            memcpy(&kanjiPacket[3], &cpL, 2);
            return SendSessionPacket(kanjiPacket, sizeof(kanjiPacket), true);
        };

        auto DismissPopupWindow = [&](void) {
            StopAndClearTtsAudio();
            DismissKanjiWindow();
            if (hasPopup) {
                hasPopup = false;
                popupBundle.active = false;
                cachedPopup.active = false;
                OCR_FreePopupBuffer();
                if (furiganaMode && popupTargetScreen >= 0 && popupTargetScreen < 2) {
                    furiganaDirty[0][popupTargetScreen] = true;
                    furiganaDirty[1][popupTargetScreen] = true;
                }
                for (int b = 0; b < 2; ++b) {
                    const Screen &scr = (popupTargetScreen == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
                    int scrW = (popupTargetScreen == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                    RestoreRect(scr, 0, 0, scrW, 240, getScreenRgb(popupTargetScreen), scrW, 240);
                    PresentFrame();
                }
            }
        };

        auto getActivePopupInfo = [&](const PopupEntry *&outEntry, const GlyphMap *&outGlyphs, int &outGlossScroll, int &outPosScroll) -> bool {
            if (popupBundle.active && !popupBundle.variants.empty()) {
                size_t vIdx = std::min(popupBundle.curVariantIdx, popupBundle.variants.size() - 1);
                const PopupVariant &var = popupBundle.variants[vIdx];
                if (!var.entries.empty()) {
                    size_t eIdx = std::min(popupBundle.curEntryIdx, var.entries.size() - 1);
                    outEntry = &var.entries[eIdx];
                    outGlyphs = &popupBundle.glyphs;
                    outGlossScroll = popupBundle.glossScrollY;
                    outPosScroll = popupBundle.posScrollX;
                    return true;
                }
            }
            return false;
        };

        auto KeyCodeToLabel = [&](u8 code) -> std::string {
            switch (code) {
                case 'A': return "A";
                case 'B': return "B";
                case 'X': return "X";
                case 'Y': return "Y";
                case 'L': return "L";
                case 'R': return "R";
                case 'S': return "SEL";
                case 'T': return "ST";
                case 'z': return "ZL";
                case 'r': return "ZR";
                default:  return "A";
            }
        };

        auto ShowOfflineEntries = [&](const std::vector<OfflineDict::DictEntry> &dictEntries,
                                      const std::string &ocrText,
                                      int sourceScr, int clickX, int clickY,
                                      const std::string &banner = "", uint8_t bannerLvl = 0) {
            OCR_FreePopupBuffer();
            cachedPopup.active = false;
            popupBundle = PopupBundle();
            popupBundle.active = true;
            popupBundle.sourceScreenId = (uint8_t)sourceScr;
            popupBundle.x = (uint16_t)clickX;
            popupBundle.y = (uint16_t)clickY;
            popupBundle.footerLookup = KeyCodeToLabel(OCR_KeyToCharCode(g_ocrKeys.lookup));
            popupBundle.footerMode = KeyCodeToLabel(OCR_KeyToCharCode(g_ocrKeys.modeToggle));
            popupBundle.footerAnki = KeyCodeToLabel(OCR_KeyToCharCode(g_ocrKeys.addAnki));
            popupBundle.statusBanner = banner;
            popupBundle.statusLevel = bannerLvl;

            PopupVariant var;
            var.enginesLabel = "Offline";
            var.ocrText = ocrText;

            std::unordered_map<uint64_t, OfflineFont::GlyphData> fontCache;
            std::string all0;
            all0.reserve(128);
            for (char c = 0x20; c < 0x7F; ++c) all0.push_back(c);
            all0 += banner;
            std::string all1;
            std::string all2;

            for (const auto &de : dictEntries) {
                PopupEntry pe;
                pe.matchedSurface = de.matchedSurface;
                pe.contextText = de.contextText;
                pe.headword = de.headword;
                pe.reading = de.reading;
                pe.pos = de.pos;
                pe.found = de.found;
                pe.ocrDisagreement = false;
                pe.ocrBadge = "[Offline]";
                pe.rankJlpt = de.rankJlpt;
                pe.wrappedLines = de.wrappedLines;

                all0 += "[" + pe.rankJlpt + "] Match: " + pe.matchedSurface + " -> " + pe.headword + " Text: " + pe.contextText + " Selection: ";
                all1 += pe.pos + "<>";
                for (const auto &wl : pe.wrappedLines) all1 += wl;
                all2 += pe.headword + " 【" + pe.reading + "】";
                var.entries.push_back(std::move(pe));
            }
            if (var.entries.empty()) {
                PopupEntry pe;
                pe.headword = ocrText.empty() ? "(No text)" : ocrText;
                pe.matchedSurface = pe.headword;
                pe.contextText = ocrText;
                pe.pos = "Offline OCR";
                pe.ocrBadge = "[Offline]";
                pe.found = false;
                pe.wrappedLines.push_back("No dictionary entry found.");
                all2 += pe.headword;
                all1 += pe.pos + pe.wrappedLines[0];
                var.entries.push_back(std::move(pe));
            }

            offlineFont.LoadGlyphsForText(0, all0, fontCache);
            offlineFont.LoadGlyphsForText(1, all1, fontCache);
            offlineFont.LoadGlyphsForText(2, all2, fontCache);
            for (auto &kv : fontCache) {
                PopupGlyph pg;
                pg.width = kv.second.width;
                pg.height = kv.second.height;
                pg.offsetX = kv.second.offsetX;
                pg.offsetY = kv.second.offsetY;
                pg.advanceX = kv.second.advanceX;
                pg.packed = std::move(kv.second.packed);
                popupBundle.glyphs.emplace(kv.first, std::move(pg));
            }

            popupBundle.variants.push_back(std::move(var));
            popupTargetScreen = (sourceScr == SCREEN_ID_TOP) ? SCREEN_ID_BOTTOM : SCREEN_ID_TOP;
            hasPopup = true;
            dpadHoldTicks = 0;
            RedrawBundlePopup();
        };

        auto DrawOfflineBusyBar = [&](const char *msg) {
            for (int b = 0; b < 2; ++b) {
                const Screen &bot = OSD::GetBottomScreen();
                bot.DrawRect(0, 224, 320, 16, Color(20, 20, 30));
                bot.Draw(msg, 10, 227, Color(0, 229, 255), Color::Black);
                OSD::SwapBuffers();
            }
        };

        auto RestoreOfflineBusyBar = [&](void) {
            for (int b = 0; b < 2; ++b) {
                RestoreRect(OSD::GetBottomScreen(), 0, 224, 320, 16, s_bot_rgb, BOT_WIDTH, 240);
                OSD::SwapBuffers();
            }
        };

        auto OpenOfflineKanjiWindow = [&](uint32_t kanjiCp) -> bool {
            bool lookupOk = localKanjiReady && offlineDict.LookupKanjiDetails(kanjiCp, activeOfflineKanji);
            OCR_DiagLog("KANJI_LOCAL cp=U+%04lX ready=%d lookup=%d maxHeap=%zu",
                        (unsigned long)kanjiCp, localKanjiReady ? 1 : 0, lookupOk ? 1 : 0, OCR_ProbeMaxHeap());
            if (!lookupOk) return false;
            OCR_FreeKanjiBuffer();
            kanjiTargetScreen = (popupTargetScreen == SCREEN_ID_TOP) ? SCREEN_ID_BOTTOM : SCREEN_ID_TOP;
            hasKanjiWindow = true;
            kanjiWindowIsLocal = true;
            s_kanjiScrollY = 0;
            s_kanjiMaxScrollY = 0;
            RedrawLocalKanjiWindow();
            return true;
        };

        // Render initial cursor on both buffers
        SyncBothBuffers();

        OfflineBgState bgOcr;
        bgOcr.fullScreenDone[0].store(false, std::memory_order_relaxed);
        bgOcr.fullScreenDone[1].store(false, std::memory_order_relaxed);
        ThreadEx *bgOcrThread = nullptr;
        bool bgOcrStarted = false;
        if (offlineMode && (OCR_IsNew3DS() || furiganaMode)) {
            bgOcr.model = &offlineModel;
            bgOcr.topRgb = s_top_rgb;
            bgOcr.botRgb = s_bot_rgb;
            bgOcr.cachedLines = cachedOfflineLines;
            bgOcr.titleId = Process::GetTitleID();
            bgOcr.prewarmAnkiWeb = (OCR_IsNew3DS() &&
                                    s_ankiUploadMode != OfflineAnki::MODE_ANKICONNECT &&
                                    !s_ankiUser.empty() && !s_ankiPass.empty());
            bgOcr.phase.store(1, std::memory_order_release);

            bgOcrThread = new ThreadEx(OfflineBgWorkerEntry, 32768, 0x35, 2);
            if (R_SUCCEEDED(bgOcrThread->Start(&bgOcr))) {
                bgOcrStarted = true;
                bgToastText = furiganaMode ? "Scanning for furigana..." : "Full OCR: Detecting text...";
                bgToastColor = Color(0, 229, 255);
                SyncBothBuffers();
            } else {
                delete bgOcrThread;
                bgOcrThread = nullptr;
            }
        }

        auto PauseBgOcr = [&](void) {
            if (!bgOcrStarted || bgOcr.done.load(std::memory_order_acquire)) return;
            bgOcr.pauseReq.store(true, std::memory_order_release);
            bgOcr.abortOp.store(true, std::memory_order_release);
            while (!bgOcr.paused.load(std::memory_order_acquire) && !bgOcr.done.load(std::memory_order_acquire)) {
                Sleep(Milliseconds(5));
            }
        };

        auto ResumeBgOcr = [&](void) {
            if (!bgOcrStarted || bgOcr.done.load(std::memory_order_acquire) || bgOcr.cancel.load(std::memory_order_acquire)) return;
            bgOcr.abortOp.store(false, std::memory_order_release);
            bgOcr.pauseReq.store(false, std::memory_order_release);
        };

        auto StopBgOcr = [&](void) {
            if (bgOcrThread) {
                bgOcr.cancel.store(true, std::memory_order_release);
                bgOcr.abortOp.store(true, std::memory_order_release);
                bgOcr.pauseReq.store(false, std::memory_order_release);
                if (bgOcrStarted) bgOcrThread->Join(true);
                delete bgOcrThread;
                bgOcrThread = nullptr;
                bgOcrStarted = false;
            }
        };

        auto EnsureOfflineModelLoaded = [&](void) -> bool {
            if (offlineModel.loaded) return true;
            if (bgOcrStarted && !bgOcr.done.load(std::memory_order_acquire) && bgOcr.phase.load(std::memory_order_acquire) < 2) {
                ResumeBgOcr();
                while (!offlineModel.loaded && !bgOcr.done.load(std::memory_order_acquire)) {
                    Sleep(Milliseconds(5));
                }
                PauseBgOcr();
            }
            if (!offlineModel.loaded) {
                std::string mErr;
                OfflineOcr::LoadModel(OCR_OFFLINE_MODEL_PATH, offlineModel, mErr, s_runtimeProfile == 1);
            }
            return offlineModel.loaded;
        };

        s_activeSessionSock = sock;
        s_activeSessionTx = &tx_stream;

        // 6. Interactive Modal Loop
        u64 lastLoopTick = svcGetSystemTick();
        float cpadFracX = 0.0f, cpadFracY = 0.0f;
        float cstickFracX = 0.0f, cstickFracY = 0.0f;
        while (true) {
            if (OCR_ShouldAbortForSleep()) {
                break;
            }
            if (offlineMode && bgOcrStarted) {
                int ph = bgOcr.phase.load(std::memory_order_acquire);
                int scr = bgOcr.activeScreen.load(std::memory_order_acquire);
                const char *scrLabel = (scr == SCREEN_ID_TOP) ? "Top" : "Bot";
                std::string nextToast;
                Color nextColor(0, 229, 255);
                if (ph == 1) {
                    nextToast = std::string("Full OCR (") + scrLabel + "): Detecting text...";
                } else if (ph == 2) {
                    int cur = bgOcr.progressCur.load(std::memory_order_acquire);
                    int tot = bgOcr.progressTotal.load(std::memory_order_acquire);
                    nextToast = std::string("Full OCR (") + scrLabel + "): Scanning (" + std::to_string(cur) + "/" + std::to_string(tot) + ")...";
                } else if (ph == 3) {
                    if (!bgDoneBannerStarted) {
                        bgDoneBannerStarted = true;
                        bgDoneTick = svcGetSystemTick();
                    }
                    u64 elapsedMs = (svcGetSystemTick() - bgDoneTick) / 268123ULL;
                    if (elapsedMs < 5000ULL) {
                        nextToast = bgOcr.profToast;
                        nextColor = Color(0, 255, 128);
                    }
                }
                if (nextToast != bgToastText) {
                    bgToastText = nextToast;
                    bgToastColor = nextColor;
                    SyncBothBuffers();
                }
            }
            if (offlineMode && furiganaMode) {
                bool anyBuilt = false;
                for (int scr = 0; scr < 2; ++scr) {
                    if (furiganaBuilt[scr] || !bgOcr.fullScreenDone[scr].load(std::memory_order_acquire)) continue;
                    furiganaBuilt[scr] = true;
                    std::vector<OfflineOcr::OcrLine> linesCopy;
                    {
                        Lock lock(bgOcr.cacheMutex);
                        linesCopy = cachedOfflineLines[scr];
                    }
                    if (!linesCopy.empty() && offlineDict.IsOpen()) {
                        std::vector<FuriganaItem> built;
                        for (const auto &ln : linesCopy) {
                            if (ln.text.empty()) continue;
                            std::vector<OfflineDict::FuriganaSpan> spans;
                            offlineDict.AnnotateLineFurigana(ln.text, spans);
                            if (spans.empty()) continue;
                            int lw = std::max(1, ln.cropX2 - ln.cropX1);
                            int nChars = (int)ln.chars.size();
                            for (const auto &sp : spans) {
                                int sx1 = ln.cropX1;
                                int sx2 = ln.cropX2;
                                if (nChars > 0 && sp.charStart < nChars) {
                                    int endIdx = std::min(nChars - 1, std::max(sp.charStart, sp.charEnd - 1));
                                    sx1 = ln.cropX1 + (int)std::round(ln.chars[sp.charStart].xStartRatio * (float)lw);
                                    sx2 = ln.cropX1 + (int)std::round(ln.chars[endIdx].xEndRatio * (float)lw);
                                }
                                if (sx2 <= sx1) sx2 = sx1 + 1;
                                built.push_back({sx1, sx2, ln.cropY1, ln.cropY2, sp.reading});
                            }
                        }
                        furiganaItems[scr] = std::move(built);
                        furiganaDirty[0][scr] = true;
                        furiganaDirty[1][scr] = true;
                        anyBuilt = true;
                    }
                }
                if (anyBuilt) SyncBothBuffers();
            }
            Controller::Update();
            PumpTtsAudio();
            u32 kDown = Controller::GetKeysPressed();
            u32 kHeld = Controller::GetKeysDown(false) | kDown;

            auto isRawBindTriggered = [&](u32 bind) -> bool {
                return bind != 0 && ((kHeld & bind) == bind) && ((kDown & bind) != 0);
            };
            u32 triggeredMultiMask = 0;
            const u32 allSessionBinds[] = {
                g_ocrKeys.exitSession, g_ocrKeys.modeToggle, g_ocrKeys.switchScreen,
                g_ocrKeys.addAnki, g_ocrKeys.playTts, g_ocrKeys.lookup,
                g_ocrKeys.prevEntry, g_ocrKeys.nextEntry, g_ocrKeys.prevOcr, g_ocrKeys.nextOcr
            };
            for (u32 b : allSessionBinds) {
                if ((b & (b - 1)) != 0 && isRawBindTriggered(b)) {
                    triggeredMultiMask |= b;
                }
            }
            auto isBindTriggered = [&](u32 bind) -> bool {
                if (!isRawBindTriggered(bind)) return false;
                if ((bind & (bind - 1)) == 0 && (triggeredMultiMask & bind) != 0) return false;
                return true;
            };

            if (furiganaMode && !hasPopup && !hasKanjiWindow &&
                g_ocrKeys.furigana != 0 && Controller::IsKeysPressed(g_ocrKeys.furigana)) {
                break;
            }

            // Mid-session AnkiWeb credentials dialog (post-handshake live update)
            if (Controller::IsKeysPressed(Key::Start | Key::Select | Key::L)) {
                while (!OCR_ShouldAbortForSleep()) {
                    Controller::Update();
                    if ((Controller::GetKeysDown(false) & (Key::Start | Key::Select | Key::L)) == 0) break;
                    Sleep(Milliseconds(16));
                }
                if (OCR_ShouldAbortForSleep()) break;
                OCR_OpenAnkiCredentialsDialog();
                if (OCR_ShouldAbortForSleep()) break;
                for (int b = 0; b < 2; ++b) {
                    RestoreRect(OSD::GetTopScreen(), 0, 0, TOP_WIDTH, 240, s_top_rgb, TOP_WIDTH, 240);
                    RestoreRect(OSD::GetBottomScreen(), 0, 0, BOT_WIDTH, 240, s_bot_rgb, BOT_WIDTH, 240);
                    if (hasPopup) {
                        if (isClientBundlePopup()) popupDirty[activeBuf] = true;
                        else if (s_popup_rgb) DrawPopupImage(popupTargetScreen, s_popup_rgb);
                    }
                    PresentFrame();
                }
                continue;
            }

            // Exit / Dismiss Key: Dismiss popup or exit session
            if (isBindTriggered(g_ocrKeys.exitSession)) {
                if (hasKanjiWindow) {
                    DismissKanjiWindow();
                    continue;
                }
                if (hasPopup) {
                    DismissPopupWindow();
                    continue;
                }
                break;
            }

            // [Start] Button: Launch Camera QR Scanner to scan new PSK and IP/port
            if (kDown & Key::Start) {
                if (OCR_ScanQrCode() || OCR_ShouldAbortForSleep()) {
                    break;
                }
                for (int b = 0; b < 2; ++b) {
                    RestoreRect(OSD::GetTopScreen(), 0, 0, TOP_WIDTH, 240, s_top_rgb, TOP_WIDTH, 240);
                    RestoreRect(OSD::GetBottomScreen(), 0, 0, BOT_WIDTH, 240, s_bot_rgb, BOT_WIDTH, 240);
                    if (hasPopup) {
                        if (isClientBundlePopup()) popupDirty[activeBuf] = true;
                        else if (s_popup_rgb) DrawPopupImage(popupTargetScreen, s_popup_rgb);
                    }
                    PresentFrame();
                }
                continue;
            }

            // Mode Toggle Key: Toggle between Single-Word Lookup and Region Translation
            if (isBindTriggered(g_ocrKeys.modeToggle)) {
                translateMode = !translateMode;
                if (selbox.active) {
                    selbox.active = false;
                    for (int b = 0; b < 2; ++b) {
                        PresentFrame();
                    }
                } else {
                    PresentFrame();
                }

                if (hasPopup) {
                    if (cachedPopup.active && cachedPopup.sourceScreenId < 2) {
                        const ScreenBundle &sb = screenBundles[cachedPopup.sourceScreenId];
                        cachedPopup.statusLevel = 0;
                        cachedPopup.statusBanner = translateMode
                            ? ("Mode: Selection Translate ([" + sb.footerLookup + "] 2 Corners)")
                            : ("Mode: Dictionary Lookup ([" + sb.footerLookup + "] Single Word)");
                        RedrawBundlePopup();
                    } else if (popupBundle.active) {
                        popupBundle.statusLevel = 0;
                        popupBundle.statusBanner = translateMode
                            ? ("Mode: Selection Translate ([" + popupBundle.footerLookup + "] 2 Corners)")
                            : ("Mode: Dictionary Lookup ([" + popupBundle.footerLookup + "] Single Word)");
                        RedrawBundlePopup();
                    } else {
                        uint8_t modePacket[5] = { CMD_SET_MODE, (uint8_t)(translateMode ? 1 : 0), 0, 0, 0 };
                        SendSessionPacket(modePacket, sizeof(modePacket), false);
                    }
                }
            }

            // Circle Pad movement
            int newScreen = curScreen;
            int newX = curX, newY = curY;
            bool moved = false;

            u64 nowTick = svcGetSystemTick();
            float dtScale = (float)(nowTick - lastLoopTick) / (268123.0f * 16.667f);
            lastLoopTick = nowTick;
            dtScale = std::max(0.5f, std::min(3.0f, dtScale));

            shortVector cpad = Controller::GetCirclePadPosition();
            if (abs(cpad.x) > CPAD_DEADZONE || abs(cpad.y) > CPAD_DEADZONE) {
                cpadFracX += ((float)cpad.x / (float)CPAD_SPEED_DIV) * dtScale;
                cpadFracY -= ((float)cpad.y / (float)CPAD_SPEED_DIV) * dtScale;
                int dx = (int)cpadFracX;
                int dy = (int)cpadFracY;
                cpadFracX -= (float)dx;
                cpadFracY -= (float)dy;
                if (dx != 0 || dy != 0) {
                    newX += dx;
                    newY += dy;
                    moved = true;
                }
            } else {
                cpadFracX = 0.0f;
                cpadFracY = 0.0f;
            }

            // C-Stick movement (New 3DS)
            s16 csX = 0, csY = 0;
            CTRPF_ReadCStickPosition(&csX, &csY);
            if (abs((int)csX) > 12 || abs((int)csY) > 12) {
                cstickFracX += ((float)csX / 32.0f) * dtScale;
                cstickFracY -= ((float)csY / 32.0f) * dtScale;
                int dx = (int)cstickFracX;
                int dy = (int)cstickFracY;
                cstickFracX -= (float)dx;
                cstickFracY -= (float)dy;
                if (dx != 0 || dy != 0) {
                    newX += dx;
                    newY += dy;
                    moved = true;
                }
            } else {
                cstickFracX = 0.0f;
                cstickFracY = 0.0f;
            }

            // Play TTS Audio Key: Request on-demand TTS when a popup is open (Online mode)
            if (hasPopup && !hasKanjiWindow && !offlineMode && isBindTriggered(g_ocrKeys.playTts)) {
                uint8_t ttsPkt[5] = { CMD_REQUEST_TTS, 0, 0, 0, 0 };
                if (popupBundle.active && popupBundle.fromScreenBundle) {
                    uint16_t netSpot = htons((uint16_t)popupBundle.cachedSpotIdx);
                    ttsPkt[0] = (popupBundle.sourceScreenId == SCREEN_ID_TOP) ? CMD_REQUEST_TTS_TOP : CMD_REQUEST_TTS_BOT;
                    memcpy(&ttsPkt[1], &netSpot, 2);
                    ttsPkt[3] = (uint8_t)std::min<size_t>(255, popupBundle.curVariantIdx);
                    ttsPkt[4] = (uint8_t)std::min<size_t>(255, popupBundle.curEntryIdx);
                    popupBundle.statusLevel = 0;
                    popupBundle.statusBanner = "Loading audio...";
                    RedrawBundlePopup();
                } else if (popupBundle.active && !popupBundle.variants.empty()) {
                    uint16_t netV = htons((uint16_t)popupBundle.curVariantIdx);
                    uint16_t netE = htons((uint16_t)popupBundle.curEntryIdx);
                    ttsPkt[0] = CMD_REQUEST_TTS;
                    memcpy(&ttsPkt[1], &netV, 2);
                    memcpy(&ttsPkt[3], &netE, 2);
                    popupBundle.statusLevel = 0;
                    popupBundle.statusBanner = "Loading audio...";
                    RedrawBundlePopup();
                } else if (translateMode) {
                    uint16_t sentinel = htons(0xFFFF);
                    memcpy(&ttsPkt[1], &sentinel, 2);
                    memcpy(&ttsPkt[3], &sentinel, 2);
                }
                SendSessionPacket(ttsPkt, sizeof(ttsPkt), true);
                continue;
            }

            // Screen Switch Key: Switch screen directly
            if (isBindTriggered(g_ocrKeys.switchScreen)) {
                if (!selbox.active) {
                    newScreen = (curScreen == SCREEN_ID_TOP) ? SCREEN_ID_BOTTOM : SCREEN_ID_TOP;
                    newX = (curScreen == SCREEN_ID_TOP) ? (curX * BOT_WIDTH / TOP_WIDTH) : (curX * TOP_WIDTH / BOT_WIDTH);
                    moved = true;
                }
            }

            bool touchTap = (kDown & Key::Touchpad) != 0;
            bool validTouch = false;
            // Touch Screen: Instantly jump cursor to bottom screen touch position
            if (Touch::IsDown() && (!selbox.active || selbox.screenId == SCREEN_ID_BOTTOM)) {
                UIntVector touch = Touch::GetPosition();
                if (touch.x < BOT_WIDTH && touch.y < BOT_HEIGHT) {
                    newScreen = SCREEN_ID_BOTTOM;
                    newX = (int)touch.x;
                    newY = (int)touch.y;
                    moved = true;
                    validTouch = true;
                }
            }

            // Clamp and wrap cursor between screens vertically if crossing boundary
            if (moved) {
                cursorVisible = true;
                if (!selbox.active) {
                    if (newScreen == SCREEN_ID_TOP && newY >= TOP_HEIGHT) {
                        newScreen = SCREEN_ID_BOTTOM;
                        newY = 0;
                        newX = (newX * BOT_WIDTH) / TOP_WIDTH;
                    } else if (newScreen == SCREEN_ID_BOTTOM && newY < 0) {
                        newScreen = SCREEN_ID_TOP;
                        newY = TOP_HEIGHT - 1;
                        newX = (newX * TOP_WIDTH) / BOT_WIDTH;
                    }
                }
                int maxW = (newScreen == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                newX = std::max(0, std::min(newX, maxW - 1));
                newY = std::max(0, std::min(newY, 239));

                if (newScreen != curScreen || newX != curX || newY != curY) {
                    curScreen = newScreen;
                    curX = newX;
                    curY = newY;

                    if (selbox.active) {
                        selbox.x2 = curX;
                        selbox.y2 = curY;
                    }
                    PresentFrame();
                }
            }

            // Lookup / Select Point Key or Touch Screen Tap: Execute action
            bool lookupTriggered = isBindTriggered(g_ocrKeys.lookup);
            bool touchPopupTap = touchTap && hasPopup && popupTargetScreen == SCREEN_ID_BOTTOM && !selbox.active;
            bool touchKanjiTap = touchTap && hasKanjiWindow && kanjiTargetScreen == SCREEN_ID_BOTTOM && !selbox.active;
            bool touchLookupTap = touchTap && validTouch && !translateMode && !selbox.active;
            if (lookupTriggered || touchPopupTap || touchKanjiTap || touchLookupTap) {
                if (!cursorVisible) {
                    cursorVisible = true;
                    PresentFrame();
                }
                bool isTouchAction = touchPopupTap || touchKanjiTap || touchLookupTap;
                int actionScreen = isTouchAction ? SCREEN_ID_BOTTOM : curScreen;
                int actionX = isTouchAction ? newX : curX;
                int actionY = isTouchAction ? newY : curY;

                // 0. Check if clicking/tapping inside the active Kanji Details window
                if (hasKanjiWindow && kanjiTargetScreen == actionScreen) {
                    int xOff = (actionScreen == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;
                    int popX = actionX - xOff;
                    int popY = actionY;
                    if (popX >= 0 && popX < POPUP_WIDTH && popY >= 0 && popY < POPUP_HEIGHT) {
                        int tallY = popY;
                        if (popY >= 32 && popY < 216) {
                            tallY = popY + std::max(0, std::min(s_kanjiScrollY, s_kanjiMaxScrollY));
                        } else if (popY >= 216) {
                            tallY = (KANJI_TALL_HEIGHT - 24) + (popY - 216);
                        }
                        if (kanjiWindowIsLocal) {
                            for (const auto &hs : offlineKanjiHotspots) {
                                if (popX >= hs.x1 && popX <= hs.x2 && tallY >= hs.y1 && tallY <= hs.y2) {
                                    if (!OpenOfflineKanjiWindow(hs.cp) && !offlineMode) {
                                        s_kanjiScrollY = 0;
                                        s_kanjiMaxScrollY = 0;
                                        SendKanjiLookup(hs.cp);
                                    }
                                    break;
                                }
                            }
                            continue;
                        }
                        uint8_t kWinPkt[5];
                        uint16_t netX = htons((uint16_t)popX);
                        uint16_t netY = htons((uint16_t)tallY);
                        kWinPkt[0] = CMD_CLICK_KANJI_WIN;
                        memcpy(&kWinPkt[1], &netX, 2);
                        memcpy(&kWinPkt[3], &netY, 2);
                        SendSessionPacket(kWinPkt, sizeof(kWinPkt), true);
                        continue;
                    }
                }

                // 1. Check if clicking/tapping inside the active translation popup
                if (hasPopup && popupTargetScreen == actionScreen) {
                    int xOff = (actionScreen == SCREEN_ID_TOP) ? ((TOP_WIDTH - POPUP_WIDTH) / 2) : 0;
                    int popX = actionX - xOff;
                    int popY = actionY;
                    if (popX >= 0 && popX < POPUP_WIDTH && popY >= 0 && popY < POPUP_HEIGHT) {
                        const PopupEntry *pe = nullptr;
                        const GlyphMap *pg = nullptr;
                        int gs = 0, ps = 0;
                        if (getActivePopupInfo(pe, pg, gs, ps)) {
                            uint32_t kanjiCp = 0;
                            if (TryGetKanjiAtPopupCoord(popX, popY, *pg, *pe, gs, ps, kanjiCp)) {
                                if (localKanjiReady) {
                                    if (OpenOfflineKanjiWindow(kanjiCp) || offlineMode) {
                                        continue;
                                    }
                                } else if (offlineMode) {
                                    continue;
                                }
                                s_kanjiScrollY = 0;
                                s_kanjiMaxScrollY = 0;
                                SendKanjiLookup(kanjiCp);
                                continue;
                            }
                        }
                        // Clicked inside popup, but not on a kanji:
                        // Dismiss kanji window if open, but DO NOT dismiss the translation popup
                        if (hasKanjiWindow) {
                            DismissKanjiWindow();
                        }
                        continue;
                    }
                }

                if (!translateMode) {
                    // Clicking outside popup or on other screen dismisses any kanji window
                    DismissKanjiWindow();

                    // Clear existing popup if it occupies the clicked screen
                    if (hasPopup && popupTargetScreen == curScreen) {
                        DismissPopupWindow();
                    }

                    if (offlineMode) {
                        auto stitchFromCached = [&](size_t startIdx) -> std::string {
                            const auto &lines = cachedOfflineLines[curScreen];
                            if (startIdx >= lines.size() || lines[startIdx].text.empty()) return "";
                            std::vector<bool> used(lines.size(), false);
                            used[startIdx] = true;
                            std::string out = lines[startIdx].text;

                            int rowY1 = lines[startIdx].cropY1;
                            int rowY2 = lines[startIdx].cropY2;
                            int rowH = std::max(8, rowY2 - rowY1);
                            int curTailX2 = lines[startIdx].cropX2;
                            int rowLeftX1 = lines[startIdx].cropX1;
                            for (const auto &cl : lines) {
                                if (std::abs(cl.cropY1 - rowY1) <= 6) {
                                    rowLeftX1 = std::min(rowLeftX1, cl.cropX1);
                                }
                            }

                            int curTailX1 = lines[startIdx].cropX1;
                            auto chainRow = [&](int curY1, int &tailX1, int &tailX2, int &curY2) {
                                while (true) {
                                    int bestX1 = 999999;
                                    size_t bestJ = lines.size();
                                    for (size_t j = 0; j < lines.size(); ++j) {
                                        if (!used[j] && !lines[j].text.empty() &&
                                            std::abs(lines[j].cropY1 - curY1) <= 6 &&
                                            lines[j].cropX1 >= tailX1 - 2 &&
                                            lines[j].cropX2 > tailX2 + 4 &&
                                            lines[j].cropX1 <= tailX2 + 24 &&
                                            lines[j].cropX1 < bestX1) {
                                            bestX1 = lines[j].cropX1;
                                            bestJ = j;
                                        }
                                    }
                                    if (bestJ >= lines.size()) break;
                                    used[bestJ] = true;
                                    const auto &nx = lines[bestJ];
                                    if (nx.cropX1 >= tailX2 - 4 || nx.chars.empty()) {
                                        out += nx.text;
                                    } else {
                                        float nxW = (float)std::max(1, nx.cropX2 - nx.cropX1);
                                        for (const auto &cs : nx.chars) {
                                            float cx = (float)nx.cropX1 + 0.5f * (cs.xStartRatio + cs.xEndRatio) * nxW;
                                            if (cx > (float)tailX2 - 1.0f) {
                                                uint32_t cp = cs.cp;
                                                if (cp < 0x80) { out.push_back((char)cp); }
                                                else if (cp < 0x800) {
                                                    out.push_back((char)(0xC0 | (cp >> 6)));
                                                    out.push_back((char)(0x80 | (cp & 0x3F)));
                                                } else if (cp < 0x10000) {
                                                    out.push_back((char)(0xE0 | (cp >> 12)));
                                                    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                                    out.push_back((char)(0x80 | (cp & 0x3F)));
                                                } else {
                                                    out.push_back((char)(0xF0 | (cp >> 18)));
                                                    out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                                                    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                                    out.push_back((char)(0x80 | (cp & 0x3F)));
                                                }
                                            }
                                        }
                                    }
                                    tailX1 = nx.cropX1;
                                    tailX2 = nx.cropX2;
                                    curY2 = std::max(curY2, nx.cropY2);
                                }
                            };

                            chainRow(rowY1, curTailX1, curTailX2, rowY2);

                            while (true) {
                                int maxNextY1 = rowY2 + std::max(14, (int)(rowH * 1.25f));
                                int maxNextX1 = std::max(rowLeftX1 + 48, curTailX2);
                                int bestNextY1 = 999999;
                                for (size_t j = 0; j < lines.size(); ++j) {
                                    if (used[j] || lines[j].text.empty()) continue;
                                    int nh = std::max(1, lines[j].cropY2 - lines[j].cropY1);
                                    if (lines[j].cropY1 >= rowY2 - 4 &&
                                        lines[j].cropY1 <= maxNextY1 &&
                                        nh >= rowH / 2 && nh <= rowH * 2 &&
                                        lines[j].cropX1 >= rowLeftX1 - 32 &&
                                        lines[j].cropX1 <= maxNextX1) {
                                        bestNextY1 = std::min(bestNextY1, lines[j].cropY1);
                                    }
                                }
                                if (bestNextY1 >= 999999) break;

                                int bestNextX1 = 999999;
                                size_t nextIdx = lines.size();
                                for (size_t j = 0; j < lines.size(); ++j) {
                                    if (used[j] || lines[j].text.empty()) continue;
                                    int nh = std::max(1, lines[j].cropY2 - lines[j].cropY1);
                                    if (lines[j].cropY1 >= rowY2 - 4 &&
                                        lines[j].cropY1 <= bestNextY1 + 6 &&
                                        nh >= rowH / 2 && nh <= rowH * 2 &&
                                        lines[j].cropX1 >= rowLeftX1 - 32 &&
                                        lines[j].cropX1 <= maxNextX1 &&
                                        lines[j].cropX1 < bestNextX1) {
                                        bestNextX1 = lines[j].cropX1;
                                        nextIdx = j;
                                    }
                                }
                                if (nextIdx >= lines.size()) break;

                                used[nextIdx] = true;
                                out += lines[nextIdx].text;
                                rowY1 = lines[nextIdx].cropY1;
                                rowY2 = lines[nextIdx].cropY2;
                                rowH = std::max(8, rowY2 - rowY1);
                                curTailX1 = lines[nextIdx].cropX1;
                                curTailX2 = lines[nextIdx].cropX2;
                                rowLeftX1 = std::min(rowLeftX1, lines[nextIdx].cropX1);
                                chainRow(rowY1, curTailX1, curTailX2, rowY2);
                            }
                            return out;
                        };

                        // Check cached OCR lines first for instant 0-ms lookup (prefer widest matching box)
                        OfflineOcr::OcrLine hitCopy;
                        std::string stitchedText;
                        bool foundCached = false;
                        {
                            Lock lock(bgOcr.cacheMutex);
                            const auto &lines = cachedOfflineLines[curScreen];
                            size_t hitIdx = 0;
                            int bestW = -1;
                            for (size_t i = 0; i < lines.size(); ++i) {
                                const auto &cl = lines[i];
                                if (!cl.text.empty() &&
                                    curX >= cl.cropX1 && curX <= cl.cropX2 &&
                                    curY >= cl.cropY1 - 3 && curY <= cl.cropY2 + 3) {
                                    int w = cl.cropX2 - cl.cropX1;
                                    if (w > bestW) {
                                        bestW = w;
                                        hitCopy = cl;
                                        hitIdx = i;
                                        foundCached = true;
                                    }
                                }
                            }
                            if (foundCached && !hitCopy.text.empty()) {
                                stitchedText = stitchFromCached(hitIdx);
                            }
                        }

                        std::vector<OfflineDict::DictEntry> dictEnts;
                        if (foundCached && !hitCopy.text.empty()) {
                            int charIdx = 0;
                            if (!hitCopy.chars.empty()) {
                                int cw = std::max(1, hitCopy.cropX2 - hitCopy.cropX1);
                                float clickRatio = (float)(curX - hitCopy.cropX1) / (float)cw;
                                float bestDist = 1e9f;
                                for (size_t ci = 0; ci < hitCopy.chars.size(); ++ci) {
                                    float mid = 0.5f * (hitCopy.chars[ci].xStartRatio + hitCopy.chars[ci].xEndRatio);
                                    float d = std::fabs(mid - clickRatio);
                                    if (d < bestDist) {
                                        bestDist = d;
                                        charIdx = (int)ci;
                                    }
                                }
                            }
                            offlineDict.LookupWordAt(stitchedText, charIdx, dictEnts, OCR_IsLookupSnapToWord());
                            ShowOfflineEntries(dictEnts, stitchedText, curScreen, curX, curY, "", 0);
                            continue;
                        }

                        DrawOfflineBusyBar("Running Offline OCR...");
                        PauseBgOcr();
                        if (!EnsureOfflineModelLoaded()) { RestoreOfflineBusyBar(); ResumeBgOcr(); continue; }
                        popupBundle = PopupBundle();
                        const int srcW = (curScreen == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                        const int srcH = (curScreen == SCREEN_ID_TOP) ? TOP_HEIGHT : BOT_HEIGHT;
                        OfflineOcr::OcrLine line;
                        int charIdx = 0;
                        std::string oErr;
                        u64 t0 = svcGetSystemTick();
                        bool ok = OfflineOcr::RunWord(getScreenRgb(curScreen), srcW, srcH, curX, curY,
                                                      offlineModel, line, charIdx, oErr, true, nullptr, 2,
                                                      OCR_IsLookupSnapToWord());
                        u64 ocrMs = (svcGetSystemTick() - t0) / 268123;
                        if (ok && !line.text.empty()) {
                            DrawOfflineBusyBar("Looking up dictionary...");
                            // Normalize char span ratios to cropX1..cropX2 (excluding right-padding)
                            int ch = std::max(1, line.cropY2 - line.cropY1);
                            int cw = std::max(1, line.cropX2 - line.cropX1);
                            int targetW = std::max(16, std::min(224, (int)std::round((float)cw * 48.0f * 0.65f / (float)ch)));
                            int paddedW = std::min(224, ((targetW + 7) / 8) * 8);
                            float unpadScale = (float)paddedW / (float)targetW;
                            OfflineOcr::OcrLine cachedCopy = line;
                            for (auto &cs : cachedCopy.chars) {
                                cs.xStartRatio = std::min(1.0f, cs.xStartRatio * unpadScale);
                                cs.xEndRatio = std::min(1.0f, cs.xEndRatio * unpadScale);
                            }
                            std::string wordText;
                            {
                                Lock lock(bgOcr.cacheMutex);
                                auto &lines = cachedOfflineLines[curScreen];
                                lines.erase(
                                    std::remove_if(lines.begin(), lines.end(), [&](const OfflineOcr::OcrLine &cl) {
                                        return std::abs(cl.cropY1 - cachedCopy.cropY1) <= 6 &&
                                               cl.cropX1 >= cachedCopy.cropX1 - 2 &&
                                               cl.cropX2 <= cachedCopy.cropX2 + 2;
                                    }),
                                    lines.end());
                                size_t newIdx = lines.size();
                                lines.push_back(std::move(cachedCopy));
                                wordText = stitchFromCached(newIdx);
                            }
                            if (wordText.empty()) wordText = line.text;

                            u64 td0 = svcGetSystemTick();
                            offlineDict.LookupWordAt(wordText, charIdx, dictEnts, OCR_IsLookupSnapToWord());
                            if (curScreen == SCREEN_ID_BOTTOM) RestoreOfflineBusyBar();
                            ShowOfflineEntries(dictEnts, wordText, curScreen, curX, curY, "", 0);
                        } else {
                            RestoreOfflineBusyBar();
                            ShowOfflineEntries(dictEnts, ok ? "" : oErr, curScreen, curX, curY,
                                               ok ? "No text detected" : oErr, 2);
                        }
                        ResumeBgOcr();
                        Controller::Update();
                        continue;
                    }

                    size_t hitSpotIdx = 0;
                    if (curScreen < 2 && screenBundles[curScreen].ready &&
                        FindScreenSpot(screenBundles[curScreen], curX, curY, hitSpotIdx)) {
                        // Instant 0-network local lookup: materialize only this spot + its glyphs
                        OCR_FreePopupBuffer();
                        cachedPopup.active = false;
                        if (MaterializeSpotToPopupBundle(screenBundles[curScreen], hitSpotIdx, (uint16_t)curX, (uint16_t)curY, popupBundle)) {
                            popupTargetScreen = (curScreen == SCREEN_ID_TOP) ? SCREEN_ID_BOTTOM : SCREEN_ID_TOP;
                            hasPopup = true;
                            dpadHoldTicks = 0;
                            RedrawBundlePopup();
                            continue;
                        }
                    }

                    // Fallback to server click if screen bundle is still arriving or click was far from detected text
                    OCR_DiagLog("CLICK_SERVER scr=%d x=%d y=%d sbReady=%d sbSpots=%zu",
                                curScreen, curX, curY,
                                (curScreen < 2 && screenBundles[curScreen].ready) ? 1 : 0,
                                (curScreen < 2) ? screenBundles[curScreen].spots.size() : 0);
                    uint8_t clickPacket[5];
                    uint16_t netX = htons((uint16_t)curX);
                    uint16_t netY = htons((uint16_t)curY);
                    clickPacket[0] = (uint8_t)curScreen;
                    memcpy(&clickPacket[1], &netX, 2);
                    memcpy(&clickPacket[3], &netY, 2);

                    SendSessionPacket(clickPacket, sizeof(clickPacket), false);
                } else if (!selbox.active) {
                    DismissKanjiWindow();
                    // Region translation Point 1
                    selbox.screenId = curScreen;
                    selbox.x1 = curX;
                    selbox.y1 = curY;
                    selbox.x2 = curX;
                    selbox.y2 = curY;
                    selbox.active = true;
                    PresentFrame();
                } else {
                    // Region translation Point 2: send region bounding box
                    selbox.active = false;
                    for (int b = 0; b < 2; ++b) {
                        PresentFrame();
                    }

                    if (offlineMode) {
                        int rx1 = std::min(selbox.x1, curX);
                        int ry1 = std::min(selbox.y1, curY);
                        int rx2 = std::max(selbox.x1, curX);
                        int ry2 = std::max(selbox.y1, curY);

                        // Reuse Full Screen OCR results when available instead of re-running localised OCR
                        std::vector<std::string> cachedLineTexts;
                        if (bgOcr.fullScreenDone[selbox.screenId].load(std::memory_order_acquire)) {
                            struct RegSeg { int y1, x1; std::string text; };
                            std::vector<RegSeg> segs;
                            {
                                Lock lock(bgOcr.cacheMutex);
                                const auto &lines = cachedOfflineLines[selbox.screenId];
                                for (const auto &l : lines) {
                                    if (l.text.empty()) continue;
                                    int ovY = std::min(l.cropY2, ry2) - std::max(l.cropY1, ry1);
                                    int lh = std::max(1, l.cropY2 - l.cropY1);
                                    int midY = (l.cropY1 + l.cropY2) / 2;
                                    if (ovY <= 0 || (ovY * 2 < lh && (midY < ry1 - 2 || midY > ry2 + 2))) continue;
                                    if (l.cropX2 < rx1 || l.cropX1 > rx2) continue;

                                    std::string segText;
                                    if (!l.chars.empty()) {
                                        int lw = std::max(1, l.cropX2 - l.cropX1);
                                        for (const auto &cs : l.chars) {
                                            float cx = (float)l.cropX1 + 0.5f * (cs.xStartRatio + cs.xEndRatio) * (float)lw;
                                            if (cx >= (float)(rx1 - 3) && cx <= (float)(rx2 + 3)) {
                                                uint32_t cp = cs.cp;
                                                if (cp < 0x80) segText.push_back((char)cp);
                                                else if (cp < 0x800) {
                                                    segText.push_back((char)(0xC0 | (cp >> 6)));
                                                    segText.push_back((char)(0x80 | (cp & 0x3F)));
                                                } else if (cp < 0x10000) {
                                                    segText.push_back((char)(0xE0 | (cp >> 12)));
                                                    segText.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                                    segText.push_back((char)(0x80 | (cp & 0x3F)));
                                                } else {
                                                    segText.push_back((char)(0xF0 | (cp >> 18)));
                                                    segText.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                                                    segText.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                                                    segText.push_back((char)(0x80 | (cp & 0x3F)));
                                                }
                                            }
                                        }
                                    } else {
                                        segText = l.text;
                                    }
                                    if (!segText.empty()) {
                                        segs.push_back({l.cropY1, l.cropX1, std::move(segText)});
                                    }
                                }
                            }
                            std::sort(segs.begin(), segs.end(), [](const RegSeg &a, const RegSeg &b) {
                                if (std::abs(a.y1 - b.y1) > 10) return a.y1 < b.y1;
                                return a.x1 < b.x1;
                            });
                            for (size_t si = 0; si < segs.size(); ++si) {
                                if (!cachedLineTexts.empty() && si > 0 && std::abs(segs[si].y1 - segs[si - 1].y1) <= 10) {
                                    cachedLineTexts.back() += segs[si].text;
                                } else {
                                    cachedLineTexts.push_back(segs[si].text);
                                }
                            }
                        }

                        if (!cachedLineTexts.empty()) {
                            popupBundle = PopupBundle();
                            std::vector<OfflineDict::DictEntry> dictEnts;
                            offlineDict.GlossRegion(cachedLineTexts, dictEnts);
                            std::string joined;
                            for (size_t li = 0; li < cachedLineTexts.size(); ++li) {
                                if (li > 0) joined += " ";
                                joined += cachedLineTexts[li];
                            }
                            ShowOfflineEntries(dictEnts, joined, selbox.screenId, curX, curY, "", 0);
                            Controller::Update();
                            continue;
                        }

                        PauseBgOcr();
                        if (!EnsureOfflineModelLoaded()) { ResumeBgOcr(); continue; }
                        popupBundle = PopupBundle();
                        DrawOfflineBusyBar("Running Offline Region OCR...");
                        const int srcW = (selbox.screenId == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                        const int srcH = (selbox.screenId == SCREEN_ID_TOP) ? TOP_HEIGHT : BOT_HEIGHT;
                        std::vector<OfflineOcr::OcrLine> lines;
                        std::string oErr;
                        u64 t0 = svcGetSystemTick();
                        bool ok = OfflineOcr::RunRegion(getScreenRgb(selbox.screenId), srcW, srcH,
                                                        selbox.x1, selbox.y1, curX, curY,
                                                        offlineModel, lines, oErr, true, nullptr);
                        u64 ocrMs = (svcGetSystemTick() - t0) / 268123;
                        std::vector<std::string> lineTexts;
                        {
                            Lock lock(bgOcr.cacheMutex);
                            for (const auto &l : lines) {
                                lineTexts.push_back(l.text);
                                int ch = std::max(1, l.cropY2 - l.cropY1);
                                int cw = std::max(1, l.cropX2 - l.cropX1);
                                int targetW = std::max(16, std::min(256, (int)std::round((float)cw * 48.0f * 0.65f / (float)ch)));
                                int paddedW = std::min(256, ((targetW + 7) / 8) * 8);
                                float unpadScale = (float)paddedW / (float)targetW;
                                OfflineOcr::OcrLine cachedCopy = l;
                                for (auto &cs : cachedCopy.chars) {
                                    cs.xStartRatio = std::min(1.0f, cs.xStartRatio * unpadScale);
                                    cs.xEndRatio = std::min(1.0f, cs.xEndRatio * unpadScale);
                                }
                                cachedOfflineLines[selbox.screenId].push_back(std::move(cachedCopy));
                            }
                        }
                        std::vector<OfflineDict::DictEntry> dictEnts;
                        if (ok && !lineTexts.empty()) {
                            DrawOfflineBusyBar("Looking up dictionary...");
                            u64 td0 = svcGetSystemTick();
                            offlineDict.GlossRegion(lineTexts, dictEnts);
                            std::string joined;
                            for (size_t li = 0; li < lineTexts.size(); ++li) {
                                if (li > 0) joined += " ";
                                joined += lineTexts[li];
                            }
                            if (selbox.screenId == SCREEN_ID_BOTTOM) RestoreOfflineBusyBar();
                            ShowOfflineEntries(dictEnts, joined, selbox.screenId, curX, curY, "", 0);
                        } else {
                            RestoreOfflineBusyBar();
                            ShowOfflineEntries(dictEnts, ok ? "" : oErr, selbox.screenId, curX, curY,
                                               ok ? "No text detected" : oErr, 2);
                        }
                        ResumeBgOcr();
                        Controller::Update();
                        continue;
                    }

                    uint8_t boxCmd = (selbox.screenId == SCREEN_ID_TOP) ? CMD_TRANSLATE_TOP : CMD_TRANSLATE_BOT;
                    uint8_t pkt1[5], pkt2[5];
                    uint16_t netX1 = htons((uint16_t)selbox.x1);
                    uint16_t netY1 = htons((uint16_t)selbox.y1);
                    uint16_t netX2 = htons((uint16_t)curX);
                    uint16_t netY2 = htons((uint16_t)curY);

                    pkt1[0] = boxCmd;
                    memcpy(&pkt1[1], &netX1, 2);
                    memcpy(&pkt1[3], &netY1, 2);

                    pkt2[0] = boxCmd;
                    memcpy(&pkt2[1], &netX2, 2);
                    memcpy(&pkt2[3], &netY2, 2);

                    if (SendSessionPacket(pkt1, sizeof(pkt1), false)) {
                        SendSessionPacket(pkt2, sizeof(pkt2), false);
                    }
                }
            } else if (hasPopup) {
                if (isBindTriggered(g_ocrKeys.addAnki) && hasKanjiWindow) {
                    if (offlineMode && activeOfflineKanji.found) {
                        OfflineAnki::AnkiCard card;
                        card.titleId = Process::GetTitleID();
                        card.headword = activeOfflineKanji.literal;

                        std::string rParts;
                        if (!activeOfflineKanji.onReadings.empty()) {
                            rParts += "音: " + activeOfflineKanji.onReadings;
                        }
                        if (!activeOfflineKanji.kunReadings.empty()) {
                            if (!rParts.empty()) rParts += "  ";
                            rParts += "訓: " + activeOfflineKanji.kunReadings;
                        }
                        card.reading = rParts;

                        std::string pParts = "Kanji";
                        if (activeOfflineKanji.strokes > 0) {
                            pParts += " · Strokes: " + std::to_string(activeOfflineKanji.strokes);
                        }
                        if (activeOfflineKanji.grade > 0) {
                            pParts += " · Grade: " + std::to_string(activeOfflineKanji.grade);
                        }
                        if (activeOfflineKanji.jlpt > 0) {
                            pParts += " · JLPT N" + std::to_string(activeOfflineKanji.jlpt);
                        }
                        if (activeOfflineKanji.freq > 0) {
                            pParts += " · Freq: #" + std::to_string(activeOfflineKanji.freq);
                        }
                        if (!activeOfflineKanji.radChar.empty() || activeOfflineKanji.radNum > 0) {
                            if (!activeOfflineKanji.radChar.empty() && !activeOfflineKanji.radBase.empty() &&
                                activeOfflineKanji.radChar != activeOfflineKanji.radBase) {
                                pParts += " · Radical: " + activeOfflineKanji.radChar + " (" + activeOfflineKanji.radBase + ")";
                            } else if (!activeOfflineKanji.radChar.empty()) {
                                pParts += " · Radical: " + activeOfflineKanji.radChar;
                            } else {
                                pParts += " · Radical: #" + std::to_string(activeOfflineKanji.radNum);
                            }
                        }
                        card.pos = pParts;

                        std::string gText = activeOfflineKanji.meanings;
                        if (!activeOfflineKanji.nanori.empty()) {
                            if (!gText.empty()) gText += "\n";
                            gText += "Nanori: " + activeOfflineKanji.nanori;
                        }
                        if (!activeOfflineKanji.components.empty()) {
                            if (!gText.empty()) gText += "\n";
                            gText += "Components: ";
                            for (size_t ci = 0; ci < activeOfflineKanji.components.size(); ++ci) {
                                if (ci > 0) gText += ", ";
                                gText += activeOfflineKanji.components[ci];
                            }
                        }
                        if (!activeOfflineKanji.phonetic.empty()) {
                            if (!gText.empty()) gText += "\n";
                            gText += "Sound clue: " + activeOfflineKanji.phonetic;
                        }
                        card.gloss = gText;
                        card.context = rParts.empty()
                            ? ("Kanji " + activeOfflineKanji.literal)
                            : ("Kanji " + activeOfflineKanji.literal + " (" + rParts + ")");

                        DrawOfflineBusyBar("Uploading Kanji to Anki...");
                        u64 tUp0 = svcGetSystemTick();
                        std::string netDiag, upStatus, upErr;
                        bool uploaded = false;
                        bool netOk = OCR_EnsureNetwork(netDiag);
                        u32 netMs = (u32)((svcGetSystemTick() - tUp0) / 268123ULL);
                        if (netOk) {
                            OfflineAnki::UploadConfig ucfg;
                            ucfg.mode = s_ankiUploadMode;
                            ucfg.ankiUser = s_ankiUser;
                            ucfg.ankiPass = s_ankiPass;
                            ucfg.connectHost = s_ankiConnectHost.empty() ? s_serverLanHost : s_ankiConnectHost;
                            ucfg.connectPort = s_ankiConnectHost.empty() ? 8765 : s_ankiConnectPort;
                            ucfg.deckName = OfflineAnki::ResolveDeckName(card.titleId, "3DS OCR");
                            ucfg.netMs = netMs;
                            char fnBuf[48];
                            std::snprintf(fnBuf, sizeof(fnBuf), "3ds_%016llX_%llu.jpg",
                                          (unsigned long long)card.titleId, (unsigned long long)svcGetSystemTick());
                            card.screenshotName = fnBuf;
                            card.topRgb = s_top_rgb;
                            card.botRgb = s_bot_rgb;
                            uploaded = OfflineAnki::UploadCard(card, ucfg, upStatus, upErr);
                            if (!OCR_IsNew3DS()) {
                                OfflineAnki::CloseIdleConnection();
                            }
                        }
                        u64 upMs = (svcGetSystemTick() - tUp0) / 268123ULL;
                        char msBuf[24];
                        std::snprintf(msBuf, sizeof(msBuf), " (%.1fs)", (double)upMs / 1000.0);
                        std::string kMsg;
                        if (uploaded) {
                            kMsg = upStatus + msBuf;
                        } else {
                            std::string aErr;
                            if (OfflineAnki::QueueEntry(OCR_OFFLINE_ANKI_PATH, card.titleId,
                                                        card.headword, card.reading, card.pos,
                                                        card.gloss, card.context, aErr)) {
                                int q = OfflineAnki::CountQueued(OCR_OFFLINE_ANKI_PATH);
                                kMsg = "Kanji queued (" + std::to_string(q) + " waiting)";
                            } else {
                                kMsg = aErr;
                            }
                        }
                        DrawOfflineBusyBar(kMsg.c_str());
                        Sleep(Milliseconds(1200));
                        if (kanjiTargetScreen == SCREEN_ID_BOTTOM && (kanjiWindowIsLocal || s_kanji_tall)) {
                            if (kanjiWindowIsLocal) {
                                RedrawLocalKanjiWindow();
                            } else {
                                for (int b = 0; b < 2; ++b) {
                                    DrawKanjiCrop(kanjiTargetScreen, s_kanji_tall, s_kanjiScrollY);
                                    PresentFrame();
                                }
                            }
                        } else {
                            RestoreOfflineBusyBar();
                        }
                        continue;
                    }
                    uint8_t kanjiAnkiPkt[5] = { CMD_ADD_ANKI_KANJI, 0, 0, 0, 0 };
                    if (kanjiWindowIsLocal && activeOfflineKanji.found && activeOfflineKanji.cp != 0) {
                        uint16_t hi = htons((uint16_t)((activeOfflineKanji.cp >> 16) & 0xFFFF));
                        uint16_t lo = htons((uint16_t)(activeOfflineKanji.cp & 0xFFFF));
                        memcpy(&kanjiAnkiPkt[1], &hi, 2);
                        memcpy(&kanjiAnkiPkt[3], &lo, 2);
                    }
                    SendSessionPacket(kanjiAnkiPkt, sizeof(kanjiAnkiPkt), true);
                    continue;
                }
                // D-pad Up/Down scroll the kanji window locally (no network round-trip)
                if (hasKanjiWindow && (kanjiWindowIsLocal || s_kanji_tall)) {
                    u32 dpadMask = Key::DPadUp | Key::DPadDown;
                    u32 held = Controller::GetKeysDown(false) & dpadMask;
                    u32 trig = kDown & dpadMask;
                    if (held == 0) {
                        dpadHoldTicks = 0;
                    } else {
                        dpadHoldTicks++;
                        if (dpadHoldTicks > 14 && ((dpadHoldTicks - 14) % 3) == 0) trig |= held;
                    }
                    if (trig & Key::DPadUp) {
                        s_kanjiScrollY = std::max(0, s_kanjiScrollY - 8);
                        if (kanjiWindowIsLocal) {
                            RedrawLocalKanjiWindow();
                        } else {
                            for (int b = 0; b < 2; ++b) {
                                DrawKanjiCrop(kanjiTargetScreen, s_kanji_tall, s_kanjiScrollY);
                                PresentFrame();
                            }
                        }
                        continue;
                    } else if (trig & Key::DPadDown) {
                        s_kanjiScrollY = std::min(s_kanjiMaxScrollY, s_kanjiScrollY + 8);
                        if (kanjiWindowIsLocal) {
                            RedrawLocalKanjiWindow();
                        } else {
                            for (int b = 0; b < 2; ++b) {
                                DrawKanjiCrop(kanjiTargetScreen, s_kanji_tall, s_kanjiScrollY);
                                PresentFrame();
                            }
                        }
                        continue;
                    }
                }
                auto handleLocalNav = [&](size_t numVars, size_t numEntries, const std::string &curEngLbl,
                                          const std::string &nextEngLbl, const std::string &nextOcrTxt,
                                          const GlyphMap &activeGlyphs,
                                          const PopupEntry &curEntry, size_t &vIdx, size_t &eIdx,
                                          int &gScroll, int &pScroll, std::string &sBanner, uint8_t &sLevel,
                                          bool &sendAnki, bool &needRedraw) {
                    if (isBindTriggered(g_ocrKeys.prevEntry)) {
                        if (numEntries > 0) {
                            eIdx = (eIdx + numEntries - 1) % numEntries;
                            gScroll = 0;
                            pScroll = 0;
                            sBanner.clear();
                            needRedraw = true;
                        }
                    } else if (isBindTriggered(g_ocrKeys.nextEntry)) {
                        if (numEntries > 0) {
                            eIdx = (eIdx + 1) % numEntries;
                            gScroll = 0;
                            pScroll = 0;
                            sBanner.clear();
                            needRedraw = true;
                        }
                    } else if (isBindTriggered(g_ocrKeys.prevOcr) || isBindTriggered(g_ocrKeys.nextOcr)) {
                        if (numVars <= 1) {
                            sLevel = 0;
                            sBanner = (curEngLbl == "Gemini")
                                ? "OCR performed by Gemini"
                                : ("All 4 OCR engines agree (" + curEngLbl + ")");
                            needRedraw = true;
                        } else {
                            if (isBindTriggered(g_ocrKeys.prevOcr)) vIdx = (vIdx + numVars - 1) % numVars;
                            else vIdx = (vIdx + 1) % numVars;
                            eIdx = 0;
                            gScroll = 0;
                            pScroll = 0;
                            sLevel = 0;
                            sBanner = "OCR [" + std::to_string((int)vIdx + 1) + "/" +
                                std::to_string((int)numVars) + "] (" + nextEngLbl + "): " +
                                nextOcrTxt.substr(0, 20);
                            needRedraw = true;
                        }
                    } else if (isBindTriggered(g_ocrKeys.addAnki)) {
                        sendAnki = true;
                    } else {
                        u32 dpadMask = Key::DPadUp | Key::DPadDown | Key::DPadLeft | Key::DPadRight;
                        u32 held = (Controller::GetKeysDown(false) & dpadMask) & ~triggeredMultiMask;
                        u32 trig = (kDown & dpadMask) & ~triggeredMultiMask;
                        if (held == 0) {
                            dpadHoldTicks = 0;
                        } else {
                            dpadHoldTicks++;
                            if (dpadHoldTicks > 14 && ((dpadHoldTicks - 14) % 3) == 0) trig |= held;
                        }
                        if (trig != 0) {
                            PopupTitleLayout ptl = ComputePopupTitleLayout(activeGlyphs, curEntry);
                            int visGloss = ptl.visibleGlossLines;
                            int maxGlossY = std::max(0, (int)curEntry.wrappedLines.size() - visGloss);
                            int maxPosX = std::max(0, (int)ptl.posLines.size() - ptl.visiblePosLines);
                            int oldG = gScroll;
                            int oldP = pScroll;
                            if (trig & Key::DPadUp)        gScroll = std::max(0, gScroll - 1);
                            else if (trig & Key::DPadDown) gScroll = std::min(maxGlossY, gScroll + 1);
                            else if (trig & Key::DPadLeft) pScroll = std::max(0, pScroll - 1);
                            else if (trig & Key::DPadRight) pScroll = std::min(maxPosX, pScroll + 1);
                            if (gScroll != oldG || pScroll != oldP) {
                                sBanner.clear();
                                needRedraw = true;
                            }
                        }
                    }
                };

                if (popupBundle.active && !popupBundle.variants.empty()) {
                    PopupVariant &curVar = popupBundle.variants[popupBundle.curVariantIdx];
                    PopupEntry &curEntry = curVar.entries[popupBundle.curEntryIdx];
                    size_t nextV = isBindTriggered(g_ocrKeys.prevOcr)
                        ? ((popupBundle.curVariantIdx + popupBundle.variants.size() - 1) % popupBundle.variants.size())
                        : ((popupBundle.curVariantIdx + 1) % popupBundle.variants.size());
                    bool needRedraw = false, sendAnki = false;
                    handleLocalNav(popupBundle.variants.size(), curVar.entries.size(), curVar.enginesLabel,
                                   popupBundle.variants[nextV].enginesLabel, popupBundle.variants[nextV].ocrText,
                                   popupBundle.glyphs, curEntry,
                                   popupBundle.curVariantIdx, popupBundle.curEntryIdx,
                                   popupBundle.glossScrollY, popupBundle.posScrollX,
                                   popupBundle.statusBanner, popupBundle.statusLevel, sendAnki, needRedraw);
                    if (sendAnki) {
                        if (offlineMode) {
                            std::string glossJoined;
                            for (size_t gi = 0; gi < curEntry.wrappedLines.size(); ++gi) {
                                if (gi > 0) glossJoined += " ";
                                glossJoined += curEntry.wrappedLines[gi];
                            }
                            OfflineAnki::AnkiCard card;
                            card.titleId = Process::GetTitleID();
                            card.headword = curEntry.headword;
                            card.reading = curEntry.reading;
                            card.pos = curEntry.pos;
                            card.gloss = glossJoined;
                            card.context = curEntry.contextText;

                            popupBundle.statusLevel = 0;
                            popupBundle.statusBanner = "Uploading to Anki...";
                            RedrawBundlePopup();

                            u64 tUp0 = svcGetSystemTick();
                            std::string netDiag, upStatus, upErr;
                            bool uploaded = false;
                            bool netOk = OCR_EnsureNetwork(netDiag);
                            u32 netMs = (u32)((svcGetSystemTick() - tUp0) / 268123ULL);
                            if (netOk) {
                                OfflineAnki::UploadConfig ucfg;
                                ucfg.mode = s_ankiUploadMode;
                                ucfg.ankiUser = s_ankiUser;
                                ucfg.ankiPass = s_ankiPass;
                                ucfg.connectHost = s_ankiConnectHost.empty() ? s_serverLanHost : s_ankiConnectHost;
                                ucfg.connectPort = s_ankiConnectHost.empty() ? 8765 : s_ankiConnectPort;
                                ucfg.deckName = OfflineAnki::ResolveDeckName(card.titleId, "3DS OCR");
                                ucfg.netMs = netMs;
                                char fnBuf[48];
                                std::snprintf(fnBuf, sizeof(fnBuf), "3ds_%016llX_%llu.jpg",
                                              (unsigned long long)card.titleId, (unsigned long long)svcGetSystemTick());
                                card.screenshotName = fnBuf;
                                card.topRgb = s_top_rgb;
                                card.botRgb = s_bot_rgb;
                                uploaded = OfflineAnki::UploadCard(card, ucfg, upStatus, upErr);
                                if (!OCR_IsNew3DS()) {
                                    OfflineAnki::CloseIdleConnection();
                                }
                            }
                            u64 upMs = (svcGetSystemTick() - tUp0) / 268123ULL;
                            char msBuf[24];
                            std::snprintf(msBuf, sizeof(msBuf), " (%.1fs)", (double)upMs / 1000.0);
                            if (uploaded) {
                                popupBundle.statusLevel = 0;
                                popupBundle.statusBanner = upStatus + msBuf;
                            } else {
                                std::string aErr;
                                if (OfflineAnki::QueueEntry(OCR_OFFLINE_ANKI_PATH, card.titleId,
                                                            card.headword, card.reading,
                                                            card.pos, card.gloss, card.context, aErr)) {
                                    int q = OfflineAnki::CountQueued(OCR_OFFLINE_ANKI_PATH);
                                    popupBundle.statusLevel = 0;
                                    popupBundle.statusBanner = "Queued (" + std::to_string(q) + ") " +
                                        (upErr.empty() ? "offline" : upErr.substr(0, 20));
                                } else {
                                    popupBundle.statusLevel = 2;
                                    popupBundle.statusBanner = aErr;
                                }
                            }
                            RedrawBundlePopup();
                            continue;
                        }
                        uint8_t cmdPacket[5];
                        if (popupBundle.fromScreenBundle) {
                            uint16_t netSpot = htons((uint16_t)popupBundle.cachedSpotIdx);
                            cmdPacket[0] = (popupBundle.sourceScreenId == SCREEN_ID_TOP) ? CMD_ADD_ANKI_TOP : CMD_ADD_ANKI_BOT;
                            memcpy(&cmdPacket[1], &netSpot, 2);
                            cmdPacket[3] = (uint8_t)std::min<size_t>(255, popupBundle.curVariantIdx);
                            cmdPacket[4] = (uint8_t)std::min<size_t>(255, popupBundle.curEntryIdx);
                        } else {
                            uint16_t netV = htons((uint16_t)popupBundle.curVariantIdx);
                            uint16_t netE = htons((uint16_t)popupBundle.curEntryIdx);
                            cmdPacket[0] = CMD_ADD_ANKI;
                            memcpy(&cmdPacket[1], &netV, 2);
                            memcpy(&cmdPacket[3], &netE, 2);
                        }
                        SendSessionPacket(cmdPacket, sizeof(cmdPacket), true);
                    } else if (needRedraw) {
                        RedrawBundlePopup();
                    }
                } else {
                    // Legacy server-rendered popup navigation
                    uint8_t navCmd = 0;
                    if (isBindTriggered(g_ocrKeys.prevEntry))   navCmd = CMD_PREV_ENTRY;
                    else if (isBindTriggered(g_ocrKeys.nextEntry)) navCmd = CMD_NEXT_ENTRY;
                    else if (isBindTriggered(g_ocrKeys.prevOcr))   navCmd = CMD_PREV_OCR;
                    else if (isBindTriggered(g_ocrKeys.nextOcr))   navCmd = CMD_NEXT_OCR;
                    else if (kDown & Key::DPadUp)      navCmd = CMD_SCROLL_UP;
                    else if (kDown & Key::DPadDown)    navCmd = CMD_SCROLL_DOWN;
                    else if (kDown & Key::DPadLeft)    navCmd = CMD_POS_LEFT;
                    else if (kDown & Key::DPadRight)   navCmd = CMD_POS_RIGHT;
                    else if (isBindTriggered(g_ocrKeys.addAnki)) navCmd = CMD_ADD_ANKI;

                    if (navCmd != 0) {
                        uint8_t cmdPacket[5] = { navCmd, 0, 0, 0, 0 };
                        SendSessionPacket(cmdPacket, sizeof(cmdPacket), false);
                    }
                }
            }

            // Non-blocking poll for incoming popup image or bundle from server
            if (sock >= 0) {
                struct pollfd pfd;
                pfd.fd = sock;
                pfd.events = POLLIN;
                pfd.revents = 0;
                int pollRes = poll(&pfd, 1, 0);
                if (pollRes < 0 || (pollRes > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) && !(pfd.revents & POLLIN))) {
                    MarkDisconnected(false);
                } else if (pollRes > 0 && (pfd.revents & POLLIN)) {
                    struct ScopedUserCancel {
                        ScopedUserCancel() { s_userCancelled = false; s_userCancelEnabled = true; }
                        ~ScopedUserCancel() { s_userCancelEnabled = false; }
                    } cancelGuard;
                    uint8_t hdr[5];
                    if (recv_encrypted_frame(sock, &rx_stream, hdr, sizeof(hdr)) < 0) {
                        if (s_userCancelled) break;
                        MarkDisconnected(false);
                    } else {
                        uint8_t flagByte = hdr[0];
                        uint8_t targetScreenId = flagByte & 0x01;
                        uint32_t netImgSize = 0;
                        memcpy(&netImgSize, &hdr[1], 4);
                        uint32_t payloadSize = ntohl(netImgSize);

                        if ((flagByte & POPUP_AUDIO_FLAG)) {
                            if (payloadSize >= 0xC4 && payloadSize <= 256 * 1024) {
                                std::vector<u8> rxBuf(payloadSize);
                                if (recv_encrypted_frame(sock, &rx_stream, rxBuf.data(), payloadSize) < 0) {
                                    MarkDisconnected(false);
                                    continue;
                                }
                                auto setTtsBanner = [&](uint8_t lvl, const std::string &msg) {
                                    if (popupBundle.active) {
                                        popupBundle.statusLevel = lvl;
                                        popupBundle.statusBanner = msg;
                                        RedrawBundlePopup();
                                    }
                                };
                                if (memcmp(rxBuf.data(), "CWAV", 4) != 0 ||
                                    memcmp(rxBuf.data() + 0x40, "INFO", 4) != 0 ||
                                    memcmp(rxBuf.data() + 0xA0, "DATA", 4) != 0 ||
                                    rxBuf[0x48] != 3) {
                                    setTtsBanner(2, "Invalid BCWAV audio");
                                    continue;
                                }
                                u32 sampleRate = 0;
                                memcpy(&sampleRate, rxBuf.data() + 0x4C, 4);
                                s16 initSample = 0;
                                memcpy(&initSample, rxBuf.data() + 0x7C, 2);
                                u8 initIndex = rxBuf[0x7E];
                                u32 dataBlockSize = 0;
                                memcpy(&dataBlockSize, rxBuf.data() + 0xA4, 4);
                                u32 adpcmSize = std::min<u32>((dataBlockSize > 0x20) ? (dataBlockSize - 0x20) : 0, payloadSize - 0xC0);
                                if (sampleRate == 0 || adpcmSize == 0) {
                                    setTtsBanner(2, "Empty audio payload");
                                    continue;
                                }
                                if (!ttsCsndInited) {
                                    Result r = csndInit();
                                    if (R_FAILED(r)) {
                                        char ebuf[40];
                                        snprintf(ebuf, sizeof(ebuf), "CSND init err: 0x%08lX", (unsigned long)r);
                                        setTtsBanner(2, ebuf);
                                        continue;
                                    }
                                    int picked = -1;
                                    for (int c = 8; c < 32; ++c) {
                                        if (csndChannels & BIT(c)) {
                                            picked = c;
                                            break;
                                        }
                                    }
                                    if (picked < 0) {
                                        csndExit();
                                        setTtsBanner(2, "No CSND channel");
                                        continue;
                                    }
                                    ttsCsndInited = true;
                                    ttsCsndChn = picked;
                                }
                                StopAndClearTtsAudio();
                                if (!EnsureTtsRingBuf()) {
                                    setTtsBanner(2, "Audio ring alloc err");
                                    continue;
                                }
                                ttsAdpcmData.assign(rxBuf.data() + 0xC0, rxBuf.data() + 0xC0 + adpcmSize);
                                ttsAdpcmPred = (s32)initSample;
                                ttsAdpcmIdx = std::min<s32>(88, (s32)initIndex);
                                ttsFirstSamplePending = true;
                                ttsNibblePos = 0;
                                ttsTotalNibbles = adpcmSize * 2;
                                ttsTotalSamples = 1 + ttsTotalNibbles;
                                ttsSampleRate = sampleRate;
                                DecodeTtsSamples((s16 *)ttsRingBuf, kTtsRingTotalSamples);
                                FlushTtsRange((u32)ttsRingBuf, kTtsRingBytes);
                                u32 flags = SOUND_CHANNEL(ttsCsndChn) | SOUND_FORMAT_16BIT | SOUND_REPEAT | SOUND_LINEAR_INTERP;
                                CSND_SetChnRegs(flags, ttsRingPhysAddr, ttsRingPhysAddr, kTtsRingBytes, CSND_VOL(1.0f, 0.0f), 0);
                                CSND_SetTimer(ttsCsndChn, CSND_TIMER(sampleRate));
                                CSND_SetPlayState(ttsCsndChn, 1);
                                csndExecCmds(true);
                                ttsPlayStartTick = svcGetSystemTick();
                                ttsFilledHalves = 2;
                                ttsStreaming = true;
                                if (popupBundle.active && popupBundle.statusBanner == "Loading audio...") {
                                    setTtsBanner(0, "");
                                }
                            } else {
                                if (!DrainEncryptedPayload(sock, &rx_stream, payloadSize)) MarkDisconnected(false);
                                else if (popupBundle.active) {
                                    popupBundle.statusLevel = 2;
                                    popupBundle.statusBanner = "Audio too large";
                                    RedrawBundlePopup();
                                }
                            }
                            continue;
                        } else if ((flagByte & POPUP_FURIGANA_FLAG) && payloadSize >= 2 && payloadSize <= 128 * 1024 &&
                            (targetScreenId == SCREEN_ID_TOP || targetScreenId == SCREEN_ID_BOTTOM)) {
                            std::vector<u8> fbuf(payloadSize);
                            if (recv_encrypted_frame(sock, &rx_stream, fbuf.data(), payloadSize) < 0) {
                                MarkDisconnected(false);
                                continue;
                            }
                            uint16_t cnt = (uint16_t)((fbuf[0] << 8) | fbuf[1]);
                            size_t off = 2;
                            std::vector<FuriganaItem> parsed;
                            parsed.reserve(cnt);
                            for (uint16_t i = 0; i < cnt && off + 9 <= payloadSize; ++i) {
                                int fx1 = (int)((fbuf[off] << 8) | fbuf[off + 1]);
                                int fx2 = (int)((fbuf[off + 2] << 8) | fbuf[off + 3]);
                                int fy1 = (int)((fbuf[off + 4] << 8) | fbuf[off + 5]);
                                int fy2 = (int)((fbuf[off + 6] << 8) | fbuf[off + 7]);
                                uint8_t klen = fbuf[off + 8];
                                off += 9;
                                if (off + klen > payloadSize) break;
                                std::string fkana((const char *)fbuf.data() + off, klen);
                                off += klen;
                                parsed.push_back({fx1, fx2, fy1, fy2, std::move(fkana)});
                            }
                            bool hadPrev = furiganaRecv[targetScreenId] || !furiganaItems[targetScreenId].empty();
                            furiganaItems[targetScreenId] = std::move(parsed);
                            furiganaRecv[targetScreenId] = true;
                            if (hadPrev) {
                                furiganaNeedClean[0][targetScreenId] = true;
                                furiganaNeedClean[1][targetScreenId] = true;
                            }
                            furiganaDirty[0][targetScreenId] = true;
                            furiganaDirty[1][targetScreenId] = true;
                            if (furiganaRecv[0] && furiganaRecv[1] && bgToastText == "Scanning for furigana...") {
                                bgToastText.clear();
                            }
                            SyncBothBuffers();
                            continue;
                        } else if ((flagByte & POPUP_SCREEN_BUNDLE_FLAG) && payloadSize > 0 && payloadSize <= 2 * 1024 * 1024 &&
                            (targetScreenId == SCREEN_ID_TOP || targetScreenId == SCREEN_ID_BOTTOM)) {
                            SessionBuffer rawSb;
                            AutoFreeSessionBuffer rawGuard{rawSb};
                            if (!rawSb.Alloc(0x07460000, payloadSize, 0x074A0000)) {
                                OCR_DiagLog("SB_ALLOC_FAIL scr=%d sz=%lu maxHeap=%zu",
                                            targetScreenId, (unsigned long)payloadSize, OCR_ProbeMaxHeap());
                                if (!DrainEncryptedPayload(sock, &rx_stream, payloadSize)) MarkDisconnected(false);
                                continue;
                            }
                            if (recv_encrypted_frame(sock, &rx_stream, rawSb.ptr, payloadSize) < 0) {
                                MarkDisconnected(false);
                                continue;
                            }
                            bool hadCachedForScr = (popupBundle.active && popupBundle.fromScreenBundle && popupBundle.sourceScreenId == targetScreenId);
                            uint16_t savedX = popupBundle.x;
                            uint16_t savedY = popupBundle.y;
                            screenBundles[targetScreenId] = ScreenBundle();

                            ScreenBundle nextSb;
                            int parseFailStep = 0;
                            uint32_t parseRawLen = 0;
                            bool parseOk = ParseScreenBundle(rawSb, payloadSize, nextSb, &parseFailStep, &parseRawLen);
                            OCR_DiagLog("SB_RECV scr=%d sz=%lu bufSvc=%d parseOk=%d failStep=%d rawLen=%lu spots=%zu entries=%zu maxHeap=%zu",
                                        targetScreenId, (unsigned long)payloadSize, nextSb.rawBuf.isSvc ? 1 : 0,
                                        parseOk ? 1 : 0, parseFailStep, (unsigned long)parseRawLen,
                                        nextSb.spots.size(), nextSb.entryOffs.size(), OCR_ProbeMaxHeap());
                            if (parseOk && nextSb.sourceScreenId < 2) {
                                rawSb.Free();
                                uint8_t replacedScr = nextSb.sourceScreenId;
                                screenBundles[replacedScr] = std::move(nextSb);
                                if (popupBundle.active && popupBundle.fromScreenBundle && popupBundle.sourceScreenId == replacedScr) {
                                    size_t newSpotIdx = 0;
                                    if (FindScreenSpot(screenBundles[replacedScr], popupBundle.x, popupBundle.y, newSpotIdx) &&
                                        MaterializeSpotToPopupBundle(screenBundles[replacedScr], newSpotIdx, popupBundle.x, popupBundle.y, popupBundle)) {
                                        RedrawBundlePopup();
                                    } else {
                                        popupBundle.active = false;
                                        hasPopup = false;
                                        for (int b = 0; b < 2; ++b) {
                                            const Screen &scr = (popupTargetScreen == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
                                            int scrW = (popupTargetScreen == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                                            RestoreRect(scr, 0, 0, scrW, 240, getScreenRgb(popupTargetScreen), scrW, 240);
                                            PresentFrame();
                                        }
                                    }
                                }
                            } else {
                                rawSb.Free();
                                if (hadCachedForScr) {
                                    popupBundle.active = false;
                                    uint8_t clickPacket[5];
                                    uint16_t netX = htons(savedX);
                                    uint16_t netY = htons(savedY);
                                    clickPacket[0] = targetScreenId;
                                    memcpy(&clickPacket[1], &netX, 2);
                                    memcpy(&clickPacket[3], &netY, 2);
                                    SendSessionPacket(clickPacket, sizeof(clickPacket), false);
                                }
                            }
                        } else if ((flagByte & POPUP_BUNDLE_FLAG) && payloadSize > 0 && payloadSize <= 2 * 1024 * 1024 &&
                            (targetScreenId == SCREEN_ID_TOP || targetScreenId == SCREEN_ID_BOTTOM)) {
                            SessionBuffer rawSb;
                            AutoFreeSessionBuffer rawGuard{rawSb};
                            if (!rawSb.Alloc(0x07460000, payloadSize, 0x074A0000)) {
                                if (!DrainEncryptedPayload(sock, &rx_stream, payloadSize)) MarkDisconnected(false);
                                continue;
                            }
                            if (recv_encrypted_frame(sock, &rx_stream, rawSb.ptr, payloadSize) < 0) {
                                MarkDisconnected(false);
                                continue;
                            }
                            if (!HeapCanFit(std::min<size_t>(payloadSize, 49152) + 24576)) {
                                screenBundles[0] = ScreenBundle();
                                screenBundles[1] = ScreenBundle();
                                popupBundle = PopupBundle();
                            }
                            PopupBundle nextBundle;
                            bool parsed = ParsePopupBundle(rawSb.ptr, payloadSize, nextBundle);
                            rawSb.Free();
                            if (parsed) {
                                DismissKanjiWindow();
                                if (hasPopup && popupTargetScreen != targetScreenId) {
                                    for (int b = 0; b < 2; ++b) {
                                        const Screen &scr = (popupTargetScreen == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
                                        int scrW = (popupTargetScreen == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                                        RestoreRect(scr, 0, 0, scrW, 240, getScreenRgb(popupTargetScreen), scrW, 240);
                                        PresentFrame();
                                    }
                                }
                                OCR_FreePopupBuffer();
                                cachedPopup.active = false;
                                popupBundle = std::move(nextBundle);
                                popupTargetScreen = targetScreenId;
                                hasPopup = true;
                                dpadHoldTicks = 0;
                                RedrawBundlePopup();
                            }
                        } else if ((flagByte & POPUP_STATUS_FLAG) && payloadSize > 0 && payloadSize <= 65536 &&
                                   (targetScreenId == SCREEN_ID_TOP || targetScreenId == SCREEN_ID_BOTTOM)) {
                            SessionBuffer rawSb;
                            AutoFreeSessionBuffer rawGuard{rawSb};
                            if (!rawSb.Alloc(0x07460000, payloadSize, 0x074A0000)) {
                                if (!DrainEncryptedPayload(sock, &rx_stream, payloadSize)) MarkDisconnected(false);
                                continue;
                            }
                            if (recv_encrypted_frame(sock, &rx_stream, rawSb.ptr, payloadSize) < 0) {
                                MarkDisconnected(false);
                                continue;
                            }
                            if (popupBundle.active &&
                                ParseStatusBannerPacket(rawSb.ptr, payloadSize, popupBundle.glyphs,
                                                        popupBundle.statusBanner, popupBundle.statusLevel)) {
                                RedrawBundlePopup();
                            }
                            rawSb.Free();
                            if (flagByte & POPUP_ANKI_LOGIN_PROMPT_FLAG) {
                                bool updated = OCR_OpenAnkiCredentialsDialog();
                                if (updated && !s_ankiUser.empty() && !s_ankiPass.empty()) {
                                    std::string readyMsg = "AnkiWeb login set! Press [" + OCR_KeyToString(g_ocrKeys.addAnki) + "] to add";
                                    if (cachedPopup.active) {
                                        cachedPopup.statusBanner = readyMsg;
                                        cachedPopup.statusLevel = 1;
                                    } else if (popupBundle.active) {
                                        popupBundle.statusBanner = readyMsg;
                                        popupBundle.statusLevel = 1;
                                    }
                                }
                                for (int b = 0; b < 2; ++b) {
                                    RestoreRect(OSD::GetTopScreen(), 0, 0, TOP_WIDTH, 240, s_top_rgb, TOP_WIDTH, 240);
                                    RestoreRect(OSD::GetBottomScreen(), 0, 0, BOT_WIDTH, 240, s_bot_rgb, BOT_WIDTH, 240);
                                    if (hasPopup) {
                                        if (isClientBundlePopup()) popupDirty[activeBuf] = true;
                                        else if (s_popup_rgb) DrawPopupImage(popupTargetScreen, s_popup_rgb);
                                    }
                                    PresentFrame();
                                }
                            }
                        } else if ((flagByte & POPUP_KANJI_FLAG) && payloadSize == KANJI_TALL_PAYLOAD_SIZE &&
                                   (targetScreenId == SCREEN_ID_TOP || targetScreenId == SCREEN_ID_BOTTOM)) {
                            if (!s_kanjiTallBuffer.Alloc(0x07400000, KANJI_TALL_PAYLOAD_SIZE)) {
                                OCR_DiagLog("KANJI_SRV_OOM1 maxHeap=%zu", OCR_ProbeMaxHeap());
                                if (popupBundle.active && popupBundle.fromScreenBundle && popupBundle.sourceScreenId < 2) {
                                    screenBundles[1 - popupBundle.sourceScreenId] = ScreenBundle();
                                } else {
                                    screenBundles[0] = ScreenBundle();
                                    screenBundles[1] = ScreenBundle();
                                }
                            }
                            if (!s_kanjiTallBuffer.Alloc(0x07400000, KANJI_TALL_PAYLOAD_SIZE)) {
                                OCR_DiagLog("KANJI_SRV_OOM2 maxHeap=%zu", OCR_ProbeMaxHeap());
                                // Drain payload using stack buffer so TCP stream stays in sync without heap OOM
                                if (!DrainEncryptedPayload(sock, &rx_stream, payloadSize)) {
                                    MarkDisconnected(false);
                                } else {
                                    ShowOfflineStatus("Out of memory for kanji window");
                                    OSD::Notify("OCR Error: Out of memory for kanji window", Color::Red);
                                }
                                continue;
                            }
                            if (recv_encrypted_frame(sock, &rx_stream, s_kanji_tall, KANJI_TALL_PAYLOAD_SIZE) < 0) {
                                OCR_FreeKanjiBuffer();
                                hasKanjiWindow = false;
                                MarkDisconnected(false);
                            } else {
                                int contentH = ((int)s_kanji_tall[KANJI_TALL_RGB_SIZE] << 8) | (int)s_kanji_tall[KANJI_TALL_RGB_SIZE + 1];
                                if (contentH > KANJI_TALL_HEIGHT) contentH = KANJI_TALL_HEIGHT;
                                // Scrollable viewport is POPUP_HEIGHT - 24 (216px; footer is fixed)
                                s_kanjiMaxScrollY = std::max(0, contentH - (POPUP_HEIGHT - 24));
                                s_kanjiScrollY = 0;
                                kanjiTargetScreen = targetScreenId;
                                hasKanjiWindow = true;
                                kanjiWindowIsLocal = false;
                                activeOfflineKanji = OfflineDict::KanjiDetails();
                                offlineKanjiHotspots.clear();
                                for (int b = 0; b < 2; ++b) {
                                    DrawKanjiCrop(kanjiTargetScreen, s_kanji_tall, 0);
                                    PresentFrame();
                                }
                            }
                        } else if (payloadSize == POPUP_RGB_SIZE && (targetScreenId == SCREEN_ID_TOP || targetScreenId == SCREEN_ID_BOTTOM)) {
                            DismissKanjiWindow();
                            if (!s_popupBuffer.Alloc(0x07460000, POPUP_RGB_SIZE) ||
                                recv_encrypted_frame(sock, &rx_stream, s_popup_rgb, POPUP_RGB_SIZE) < 0) {
                                OCR_FreePopupBuffer();
                                MarkDisconnected(false);
                            } else {
                                if (hasPopup && popupTargetScreen != targetScreenId) {
                                    for (int b = 0; b < 2; ++b) {
                                        const Screen &scr = (popupTargetScreen == SCREEN_ID_TOP) ? OSD::GetTopScreen() : OSD::GetBottomScreen();
                                        int scrW = (popupTargetScreen == SCREEN_ID_TOP) ? TOP_WIDTH : BOT_WIDTH;
                                        RestoreRect(scr, 0, 0, scrW, 240, getScreenRgb(popupTargetScreen), scrW, 240);
                                        PresentFrame();
                                    }
                                }

                                cachedPopup.active = false;
                                popupBundle.active = false;
                                popupTargetScreen = targetScreenId;
                                hasPopup = true;

                                for (int b = 0; b < 2; ++b) {
                                    DrawPopupImage(popupTargetScreen, s_popup_rgb);
                                    PresentFrame();
                                }
                            }
                        } else {
                            // Drain unhandled/unexpected payload so TCP stream stays synchronized
                            if (payloadSize > 0) {
                                if (!DrainEncryptedPayload(sock, &rx_stream, payloadSize)) {
                                    MarkDisconnected(false);
                                }
                            }
                        }
                    }
                    if (s_userCancelled) break;
                }
            }

            if (s_userCancelled) {
                s_userCancelled = false;
                break;
            }
            if (OCR_ShouldAbortForSleep()) {
                break;
            }

            // Control frame rate
            Sleep(Milliseconds(16));
        }

        // 7. Cleanup & Restore Original Game Screens (both buffers to prevent tearing)
        ShutdownTtsCsnd();
        StopBgOcr();
        const bool abortedForSleep = OCR_ShouldAbortForSleep();
        if (!abortedForSleep) {
            for (int b = 0; b < 2; ++b) {
                RestoreRect(OSD::GetTopScreen(), 0, 0, TOP_WIDTH, 240, s_top_rgb, TOP_WIDTH, 240);
                RestoreRect(OSD::GetBottomScreen(), 0, 0, BOT_WIDTH, 240, s_bot_rgb, BOT_WIDTH, 240);
                OSD::SwapBuffers();
            }
        }

        s_activeSessionSock = -1;
        s_activeSessionTx = nullptr;

        if (sock >= 0) {
            closesocket(sock);
            sock = -1;
        }
        crypto_wipe(&tx_stream, sizeof(tx_stream));
        crypto_wipe(&rx_stream, sizeof(rx_stream));

        // Free session snapshot buffers to return ~750 KB to the game process
        OCR_FreeSessionBuffers();
        if (offlineMode) {
            OfflineAnki::CloseIdleConnection();
        }

        // Unpause game after waiting for the dismiss button release so it doesn't leak into the game
        if (!abortedForSleep) {
            WaitKeysReleased(g_ocrKeys.exitSession | (furiganaMode ? g_ocrKeys.furigana : 0));
        }
        Process::Play();
        if (!abortedForSleep) {
            Sleep(Milliseconds(30));
        }
    }

    extern "C" void HbBootLog(const char *msg);

    static void OCR_PollNetworkState(void)
    {
        if (s_networkSuspended)
            return;

        // Wait for active rendered frames after boot/HOME_EXIT before locking NDMU/AC so startup/restore isn't raced
        if (!s_networkLocked) {
            if (s_bootFrames < 10) {
                ++s_bootFrames;
                return;
            }
            if (s_lockCooldownFrames > 0) {
                --s_lockCooldownFrames;
                return;
            }
            if (s_lockFailures < 10) {
                if (s_lockFailures == 0) {
                    char buf[96];
                    snprintf(buf, sizeof(buf), "[ocr] active act=0x%lX irrst=%p susp=%d",
                        (unsigned long)g_ocrKeys.activation, (void *)irrstSharedMem, s_networkSuspended ? 1 : 0);
                    HbBootLog(buf);
                }
                OCR_LockNetwork(true);
            }
            return;
        }

        // Poll in-progress non-blocking Wi-Fi reconnect started on boot or after HOME_EXIT
        Lock lock(s_netMutex);
        if (s_networkSuspended)
            return;

        if (s_acConnecting && s_acConnEvent != 0) {
            Result w = svcWaitSynchronization(s_acConnEvent, 0);
            if (R_SUCCEEDED(w)) {
                OCR_CloseAsyncConnectLocked();
                u32 wifiStatus = 0;
                u32 apFlags = 0;
                Result stRes = 0;
                bool connected = OCR_IsWifiConnectedLocked(&wifiStatus, &apFlags, &stRes);
                u32 lastErr = 0, detailErr = 0;
                if (!connected) {
                    ACU_GetLastErrorCode(&lastErr);
                    ACU_GetLastDetailErrorCode(&detailErr);
                }
                char buf[128];
                snprintf(buf, sizeof(buf), "[ocr] wifi async done res=0x%lX st=%lu ap=0x%lX ok=%d err=0x%lX/%lX",
                    (unsigned long)stRes, (unsigned long)wifiStatus, (unsigned long)apFlags,
                    connected ? 1 : 0, (unsigned long)lastErr, (unsigned long)detailErr);
                HbBootLog(buf);
                if (!connected && s_acRetryCount < 5) {
                    ++s_acRetryCount;
                    s_acRetryFrames = 120;
                } else {
                    s_acRetryFrames = 0;
                    s_acRetryCount = 0;
                }
            } else if (++s_acConnFrames >= 600) {
                OCR_CloseAsyncConnectLocked();
                HbBootLog("[ocr] wifi async timeout");
                if (s_acRetryCount < 5) {
                    ++s_acRetryCount;
                    s_acRetryFrames = 120;
                }
            }
        } else if (s_acRetryFrames > 0) {
            if (--s_acRetryFrames == 0 && s_acInitialized) {
                OCR_StartAsyncConnectLocked("retry");
            }
        }
    }

    void OCR_UpdateFrame(void)
    {
        if (OCR_ShouldAbortForSleep()) {
            return;
        }
        OCR_PollNetworkState();

        static bool s_loggedZlZr = false;
        if (!s_loggedZlZr && (Controller::GetKeysDown(true) & (Key::ZL | Key::ZR))) {
            s_loggedZlZr = true;
            char buf[64];
            snprintf(buf, sizeof(buf), "[ocr] n3ds key=0x%lX", (unsigned long)Controller::GetKeysDown(true));
            HbBootLog(buf);
        }

        // Configurable Hotkey Combos
        if (Controller::IsKeysPressed(g_ocrKeys.activation)) {
            HbBootLog("[ocr] launch");
            OCR_LaunchSession(false);
        } else if (g_ocrKeys.furigana != 0 && Controller::IsKeysPressed(g_ocrKeys.furigana)) {
            HbBootLog("[ocr] launch_furigana");
            OCR_LaunchSession(true);
        }
    }
}
