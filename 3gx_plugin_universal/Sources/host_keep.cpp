#include <3ds.h>
#include <3ds/services/csnd.h>
#include <3ds/services/sslc.h>
#include <CTRPluginFramework.hpp>
#include "csvc.h"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <malloc.h>
#include <netdb.h>
#include <poll.h>
#include <reent.h>
#include <sys/iosupport.h>
#include <sys/socket.h>
#include <unistd.h>

#include "payload_abi.hpp"

#ifndef HOST_BUILD_ID
#define HOST_BUILD_ID 0x00000001u
#endif

extern "C" {
    void CTRPF_SessionIrrstBegin(void);
    void CTRPF_SessionIrrstEnd(void);
    void CTRPF_ReadCStickPosition(s16 *outX, s16 *outY);
}

extern "C" {
    extern Handle SOCU_handle;
    int _net_convert_error(s32 sock_retval);
    ssize_t soc_recvfrom(int sockfd, void *buf, size_t len, int flags, struct sockaddr *src_addr, socklen_t *addrlen);
    ssize_t soc_sendto(int sockfd, const void *buf, size_t len, int flags, const struct sockaddr *dest_addr, socklen_t addrlen);
}

extern "C" uint32_t Host_GetBuildId(void)
{
    return (uint32_t)HOST_BUILD_ID;
}

static OcrPayload::HostNetState s_hostNetState = {};

extern "C" OcrPayload::HostNetState *Host_GetNetState(void)
{
    return &s_hostNetState;
}

extern "C" __attribute__((weak)) void Flash(u32 color)
{
    (void)color;
}

static void Host_ProbePingEntry(void *arg)
{
    std::atomic<bool> *pong = (std::atomic<bool> *)arg;
    pong->store(true, std::memory_order_release);
}

extern "C" bool Host_ProbeCoreSchedulable(int core)
{
    if (core == 0 || core == 2) return true;
    if (core < 0 || core >= 4) return false;

    static std::atomic<int> s_probeState[4];
    int st = s_probeState[core].load(std::memory_order_acquire);
    if (st != 0) return st > 0;

    std::atomic<bool> *pong = new std::atomic<bool>(false);
    CTRPluginFramework::ThreadEx *probe = new CTRPluginFramework::ThreadEx(Host_ProbePingEntry, 4096, 0x32, core);
    if (R_FAILED(probe->Start(pong))) {
        delete probe;
        delete pong;
        s_probeState[core].store(-1, std::memory_order_release);
        return false;
    }
    for (int i = 0; i < 10; ++i) {
        if (pong->load(std::memory_order_acquire)) {
            probe->Join(true);
            delete probe;
            delete pong;
            s_probeState[core].store(1, std::memory_order_release);
            return true;
        }
        svcSleepThread(5000000ULL);
    }
    s_probeState[core].store(-1, std::memory_order_release);
    return false;
}

// Keep libctru, soc:u, and newlib/libc symbols linked into the permanent Host ELF
// so the reloadable payload can resolve them via --just-symbols=default.elf.
static const void * const kHostKeep[] = {
    (const void *)&socket,
    (const void *)&connect,
    (const void *)&send,
    (const void *)&recv,
    (const void *)&poll,
    (const void *)&getaddrinfo,
    (const void *)&freeaddrinfo,
    (const void *)&getsockopt,
    (const void *)&setsockopt,
    (const void *)&fcntl,
    (const void *)&close,
    (const void *)&closesocket,
    (const void *)&gethostid,
    (const void *)&gethostbyname,
    (const void *)&inet_addr,
    (const void *)&inet_ntoa,
    (const void *)&inet_pton,
    (const void *)&_net_convert_error,
    (const void *)&soc_recvfrom,
    (const void *)&soc_sendto,
    (const void *)&SOCU_handle,

    (const void *)&psInit,
    (const void *)&psExit,
    (const void *)&PS_GenerateRandomBytes,
    (const void *)&sslcInit,
    (const void *)&sslcExit,
    (const void *)&sslcGenerateRandomData,

    (const void *)&acInit,
    (const void *)&acExit,
    (const void *)&ACU_ConnectAsync,
    (const void *)&ACU_CreateDefaultConfig,
    (const void *)&ACU_GetLastDetailErrorCode,
    (const void *)&ACU_GetLastErrorCode,
    (const void *)&ACU_GetStatus,
    (const void *)&ACU_GetWifiStatus,
    (const void *)&ACU_SetAllowApType,
    (const void *)&ACU_SetNetworkArea,
    (const void *)&ACU_SetRequestEulaVersion,

    (const void *)&ndmuInit,
    (const void *)&ndmuExit,
    (const void *)&NDMU_EnterExclusiveState,
    (const void *)&NDMU_GetCurrentState,
    (const void *)&NDMU_GetExclusiveState,
    (const void *)&NDMU_LeaveExclusiveState,
    (const void *)&NDMU_LockState,
    (const void *)&NDMU_ResumeScheduler,
    (const void *)&NDMU_SuspendDaemons,
    (const void *)&NDMU_UnlockState,

    (const void *)&camInit,
    (const void *)&camExit,
    (const void *)&csndInit,
    (const void *)&csndExit,
    (const void *)&csndChannels,
    (const void *)&csndExecCmds,
    (const void *)&CSND_FlushDataCache,
    (const void *)&CSND_SetChnRegs,
    (const void *)&CSND_SetTimer,
    (const void *)&CSND_SetAdpcmState,
    (const void *)&CSND_SetAdpcmReload,
    (const void *)&CSND_SetPlayState,
    (const void *)&CSND_SetPlayStateR,
    (const void *)&CAMU_Activate,
    (const void *)&CAMU_ClearBuffer,
    (const void *)&CAMU_GetMaxBytes,
    (const void *)&CAMU_SetAutoExposure,
    (const void *)&CAMU_SetAutoWhiteBalance,
    (const void *)&CAMU_SetFrameRate,
    (const void *)&CAMU_SetNoiseFilter,
    (const void *)&CAMU_SetOutputFormat,
    (const void *)&CAMU_SetReceiving,
    (const void *)&CAMU_SetSize,
    (const void *)&CAMU_SetTransferBytes,
    (const void *)&CAMU_SetTrimming,
    (const void *)&CAMU_StartCapture,
    (const void *)&CAMU_StopCapture,

    (const void *)&socInit,
    (const void *)&socExit,
    (const void *)&AddDevice,
    (const void *)&RemoveDevice,
    (const void *)&FindDevice,

    (const void *)&memalign,
    (const void *)&malloc,
    (const void *)&calloc,
    (const void *)&realloc,
    (const void *)&free,
    (const void *)&fopen,
    (const void *)&fread,
    (const void *)&fwrite,
    (const void *)&fclose,
    (const void *)&snprintf,
    (const void *)&vsnprintf,
    (const void *)&strtoll,
    (const void *)&strtoull,
    (const void *)&qsort,
    (const void *)&usleep,
    (const void *)&__errno,
    (const void *)&_impure_ptr,

    (const void *)&APT_CheckNew3DS,
    (const void *)&osGetTime,
    (const void *)&svcGetSystemTick,
    (const void *)&svcSleepThread,
    (const void *)&svcControlMemoryUnsafe,
    (const void *)&svcConvertVAToPA,
    (const void *)&svcFlushProcessDataCache,
    (const void *)&svcInvalidateEntireInstructionCache,
    (const void *)&LightLock_Init,
    (const void *)&LightLock_Lock,
    (const void *)&LightLock_Unlock,
    (const void *)&LightEvent_Init,
    (const void *)&LightEvent_Wait,
    (const void *)&LightEvent_Signal,
    (const void *)&Host_GetBuildId,
    (const void *)&Host_GetNetState,
    (const void *)&Host_ProbeCoreSchedulable,
    (const void *)&CTRPF_SessionIrrstBegin,
    (const void *)&CTRPF_SessionIrrstEnd,
    (const void *)&CTRPF_ReadCStickPosition,
};

extern "C" const void * const * Host_GetKeepTable(void)
{
    return kHostKeep;
}
