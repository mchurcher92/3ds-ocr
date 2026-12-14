#include "plugin_updater.hpp"
#include "ocr_client.hpp"
#include "github_ca_bundle.hpp"
#include "sha256.h"

#include <3ds.h>
#include <3ds/services/sslc.h>
#include <CTRPluginFramework.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <netdb.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

using namespace CTRPluginFramework;

namespace PluginUpdater
{
namespace
{
    static const char *kGitHubOwnerRepo = "mchurcher92/3ds-ocr";
    static const char *kUpdateStatePath = "/luma/ocr_update_state.txt";
    static const char *kPluginsDir      = "/luma/plugins";
    static const char *kOfflineDir      = "/luma/ocr_offline";
    static const int   kIoTimeoutMs     = 15000;
    static const int   kMaxRedirects    = 5;

    static const char *kKnownOfflineFiles[] = {
        "jmdict_offline.bin",
        "kanjidic_offline.bin",
        "font_pack.bin",
        "ocr_det_int8.bin",
        "ocr_ppocrv4_int8.bin",
    };

    // -------------------------------------------------------------------------
    // String & filesystem helpers
    // -------------------------------------------------------------------------

    static std::string ToLowerAscii(const std::string &s)
    {
        std::string out = s;
        for (size_t i = 0; i < out.size(); ++i) {
            out[i] = (char)std::tolower((unsigned char)out[i]);
        }
        return out;
    }

    static bool EndsWithNoCase(const std::string &s, const char *suffix)
    {
        size_t slen = std::strlen(suffix);
        if (s.size() < slen) return false;
        std::string tail = ToLowerAscii(s.substr(s.size() - slen));
        return tail == suffix;
    }

    static std::string FormatBytes(uint64_t bytes)
    {
        char buf[32];
        if (bytes >= 1024ULL * 1024ULL) {
            double mb = (double)bytes / (1024.0 * 1024.0);
            std::snprintf(buf, sizeof(buf), "%.1f MB", mb);
        } else if (bytes >= 1024ULL) {
            double kb = (double)bytes / 1024.0;
            std::snprintf(buf, sizeof(buf), "%.1f KB", kb);
        } else {
            std::snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
        }
        return std::string(buf);
    }

    static bool FileExists(const char *path, uint64_t *outSize = nullptr)
    {
        if (!path || !*path) return false;
        if (File::Exists(path) != 1) return false;
        if (outSize) {
            File f;
            if (File::Open(f, path, File::READ) != File::SUCCESS) return false;
            *outSize = f.GetSize();
            f.Close();
        }
        return true;
    }

    static bool DirExists(const char *path)
    {
        if (!path || !*path) return false;
        return Directory::IsExists(path) == 1;
    }

    static void EnsureDirExists(const char *path)
    {
        if (!path || !*path) return;
        std::string cur;
        for (const char *p = path; *p; ++p) {
            if (*p == '/' && cur.size() > 1) {
                if (Directory::IsExists(cur) != 1) {
                    Directory::Create(cur);
                }
            }
            cur.push_back(*p);
        }
        if (!cur.empty() && cur.back() == '/') {
            cur.pop_back();
        }
        if (!cur.empty() && Directory::IsExists(cur) != 1) {
            Directory::Create(cur);
        }
    }

    static bool AtomicReplaceFile(const char *tmpPath, const char *destPath, std::string &err)
    {
        std::string bakPath = std::string(destPath) + ".bak";
        bool hadExisting = (File::Exists(destPath) == 1);
        if (hadExisting) {
            if (File::Exists(bakPath) == 1) {
                File::Remove(bakPath);
            }
            if (File::Rename(destPath, bakPath) != File::SUCCESS) {
                err = "Failed to back up " + std::string(destPath);
                File::Remove(tmpPath);
                return false;
            }
        }
        if (File::Rename(tmpPath, destPath) == File::SUCCESS) {
            if (hadExisting) {
                File::Remove(bakPath);
            }
            return true;
        }
        if (hadExisting) {
            File::Rename(bakPath, destPath);
        }
        err = "Failed to replace " + std::string(destPath);
        File::Remove(tmpPath);
        return false;
    }

    // -------------------------------------------------------------------------
    // Local update state (/luma/ocr_update_state.txt)
    // -------------------------------------------------------------------------

    static std::map<std::string, std::string> LoadUpdateState(void)
    {
        std::map<std::string, std::string> state;
        File f;
        if (File::Open(f, kUpdateStatePath, File::READ) != File::SUCCESS) {
            return state;
        }
        u64 sz = f.GetSize();
        if (sz == 0 || sz > 65536) {
            f.Close();
            return state;
        }
        std::string buf((size_t)sz, '\0');
        int r = f.Read(&buf[0], (u32)sz);
        f.Close();
        if (r != File::SUCCESS) {
            return state;
        }

        size_t pos = 0;
        while (pos < buf.size()) {
            size_t nl = buf.find('\n', pos);
            std::string line = (nl == std::string::npos) ? buf.substr(pos) : buf.substr(pos, nl - pos);
            pos = (nl == std::string::npos) ? buf.size() : nl + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
                line.pop_back();
            }
            if (line.empty() || line[0] == '#') continue;
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            state[line.substr(0, eq)] = line.substr(eq + 1);
        }
        return state;
    }

    static void SaveUpdateState(const std::map<std::string, std::string> &state)
    {
        EnsureDirExists("/luma");
        std::string tmp = std::string(kUpdateStatePath) + ".tmp";
        std::string out;
        for (std::map<std::string, std::string>::const_iterator it = state.begin(); it != state.end(); ++it) {
            out += it->first + "=" + it->second + "\n";
        }
        File f;
        if (File::Open(f, tmp, File::WRITE | File::CREATE | File::TRUNCATE) != File::SUCCESS) {
            return;
        }
        if (!out.empty()) {
            if (f.Write(out.data(), (u32)out.size()) != File::SUCCESS) {
                f.Close();
                File::Remove(tmp);
                return;
            }
        }
        f.Flush();
        f.Close();
        std::string err;
        AtomicReplaceFile(tmp.c_str(), kUpdateStatePath, err);
    }

    // -------------------------------------------------------------------------
    // Lightweight UI status / progress drawing on bottom screen
    // -------------------------------------------------------------------------

    static void DrawStatusScreen(const std::string &title, const std::string &line1,
                                 const std::string &line2, int pct = -1, bool showCancel = false)
    {
        const Screen &bot = OSD::GetBottomScreen();
        bot.DrawRect(0, 0, 320, 240, Color(18, 22, 32), true);
        bot.DrawRect(0, 0, 320, 24, Color(34, 44, 68), true);
        bot.Draw(title, 10, 6, Color(255, 230, 115), Color(34, 44, 68));

        bot.Draw(line1, 14, 52, Color::White, Color(18, 22, 32));
        if (!line2.empty()) {
            bot.Draw(line2, 14, 72, Color(175, 200, 230), Color(18, 22, 32));
        }

        if (pct >= 0) {
            if (pct > 100) pct = 100;
            int barX = 14, barY = 104, barW = 292, barH = 18;
            bot.DrawRect(barX, barY, barW, barH, Color(40, 48, 66), true);
            bot.DrawRect(barX, barY, barW, barH, Color(90, 115, 160), false);
            int fillW = ((barW - 4) * pct) / 100;
            if (fillW > 0) {
                bot.DrawRect(barX + 2, barY + 2, fillW, barH - 4, Color(85, 195, 130), true);
            }
            char pctBuf[16];
            std::snprintf(pctBuf, sizeof(pctBuf), "%d%%", pct);
            bot.Draw(pctBuf, barX + barW / 2 - 10, barY + 4, Color::White, Color(40, 48, 66));
        }

        if (showCancel) {
            bot.Draw("[B] Cancel", 14, 212, Color(255, 175, 120), Color(18, 22, 32));
        }
        OSD::SwapBuffers();
    }

    // -------------------------------------------------------------------------
    // TLS / Socket helpers (heap-allocated to protect 3DS stack)
    // -------------------------------------------------------------------------

    static int PollSliced(int sock, short events, int timeoutMs, short &reventsOut, bool allowBCancel)
    {
        reventsOut = 0;
        int elapsed = 0;
        while (elapsed < timeoutMs) {
            if (OCR_ShouldAbortUpdater()) return -2;
            if (allowBCancel) {
                Controller::Update();
                if (Controller::GetKeysPressed() & Key::B) {
                    return -3;
                }
            }
            int slice = std::min(150, timeoutMs - elapsed);
            struct pollfd pfd;
            pfd.fd = sock;
            pfd.events = events;
            pfd.revents = 0;
            int r = poll(&pfd, 1, slice);
            if (r > 0) {
                reventsOut = pfd.revents;
                return 1;
            }
            if (r < 0 && errno != EINTR) return -1;
            elapsed += slice;
        }
        return 0;
    }

    static int TcpConnectTimeout(const std::string &host, uint16_t port, int timeoutMs,
                                 bool allowBCancel, std::string &err)
    {
        struct addrinfo hints;
        std::memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        char portBuf[16];
        std::snprintf(portBuf, sizeof(portBuf), "%u", (unsigned)port);
        struct addrinfo *res = nullptr;
        int gai = getaddrinfo(host.c_str(), portBuf, &hints, &res);
        if (gai != 0 || !res) {
            err = "DNS lookup failed for " + host;
            if (res) freeaddrinfo(res);
            return -1;
        }

        int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (sock < 0) {
            err = "Socket creation failed";
            freeaddrinfo(res);
            return -1;
        }

        int flags = fcntl(sock, F_GETFL, 0);
        if (flags >= 0) fcntl(sock, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(sock, res->ai_addr, res->ai_addrlen);
        freeaddrinfo(res);

        if (rc < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EAGAIN) {
            err = "TCP connect failed to " + host;
            close(sock);
            return -1;
        }

        if (rc < 0) {
            short revents = 0;
            int sel = PollSliced(sock, POLLOUT, timeoutMs, revents, allowBCancel);
            if (sel <= 0 || (revents & (POLLERR | POLLHUP | POLLNVAL))) {
                err = (sel == -3) ? "Cancelled by user" : ("TCP connect timed out: " + host);
                close(sock);
                return -1;
            }
            int soErr = 0;
            socklen_t soLen = sizeof(soErr);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &soLen) == 0) {
                // On Nintendo 3DS soc:u, SO_ERROR retains raw -26 (SOC EINPROGRESS) upon connect completion
                if (soErr != 0 && soErr != -26 && soErr != EINPROGRESS) {
                    err = "TCP connect error (" + std::to_string(soErr) + ") to " + host;
                    close(sock);
                    return -1;
                }
            }
        }
        int rcvBuf = 65536;
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
        return sock;
    }

    struct BioCtx {
        int sock;
        bool allowBCancel;
        bool cancelledByUser;
        bool nonBlockOnly;
        std::vector<uint8_t> rxBuf;
        size_t rxPos;
        size_t rxLen;
    };

    static int BioSend(void *ctx, const unsigned char *buf, size_t len)
    {
        BioCtx *bc = (BioCtx *)ctx;
        size_t chunk = std::min<size_t>(len, 4096);
        int ret = send(bc->sock, (const char *)buf, chunk, 0);
        if (ret >= 0) return ret;
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return MBEDTLS_ERR_NET_SEND_FAILED;
        }
        short revents = 0;
        int sel = PollSliced(bc->sock, POLLOUT, kIoTimeoutMs, revents, bc->allowBCancel);
        if (sel == -3) { bc->cancelledByUser = true; return MBEDTLS_ERR_NET_SEND_FAILED; }
        if (sel == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
        if (sel < 0) return MBEDTLS_ERR_NET_SEND_FAILED;
        ret = send(bc->sock, (const char *)buf, chunk, 0);
        if (ret < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_WRITE;
            return MBEDTLS_ERR_NET_SEND_FAILED;
        }
        return ret;
    }

    static int BioRecv(void *ctx, unsigned char *buf, size_t len)
    {
        BioCtx *bc = (BioCtx *)ctx;
        if (len == 0) return 0;
        if (bc->rxPos < bc->rxLen) {
            size_t avail = bc->rxLen - bc->rxPos;
            size_t take = std::min(len, avail);
            std::memcpy(buf, bc->rxBuf.data() + bc->rxPos, take);
            bc->rxPos += take;
            if (bc->rxPos == bc->rxLen) {
                bc->rxPos = 0;
                bc->rxLen = 0;
            }
            return (int)take;
        }

        if (bc->rxBuf.empty()) {
            bc->rxBuf.resize(32768);
        }
        int ret = recv(bc->sock, (char *)bc->rxBuf.data(), bc->rxBuf.size(), 0);
        if (ret < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                return MBEDTLS_ERR_NET_RECV_FAILED;
            }
            if (bc->nonBlockOnly) {
                return MBEDTLS_ERR_SSL_WANT_READ;
            }
            short revents = 0;
            int sel = PollSliced(bc->sock, POLLIN, kIoTimeoutMs, revents, bc->allowBCancel);
            if (sel == -3) { bc->cancelledByUser = true; return MBEDTLS_ERR_NET_RECV_FAILED; }
            if (sel == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
            if (sel < 0) return MBEDTLS_ERR_NET_RECV_FAILED;
            ret = recv(bc->sock, (char *)bc->rxBuf.data(), bc->rxBuf.size(), 0);
            if (ret < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_READ;
                return MBEDTLS_ERR_NET_RECV_FAILED;
            }
        }
        if (ret == 0) return 0;

        size_t got = (size_t)ret;
        size_t take = std::min(len, got);
        std::memcpy(buf, bc->rxBuf.data(), take);
        if (take < got) {
            bc->rxPos = take;
            bc->rxLen = got;
        } else {
            bc->rxPos = 0;
            bc->rxLen = 0;
        }
        return (int)take;
    }

    static int Entropy3ds(void *data, unsigned char *output, size_t len, size_t *olen)
    {
        (void)data;
        static uint32_t ctr = 1;
        struct {
            uint8_t   hw_rng[32];
            uint64_t  t1;
            uint64_t  t2;
            uint32_t  ip;
            uint32_t  ctr;
            uintptr_t stack_addr;
        } raw;
        uint8_t seed[32];

        std::memset(&raw, 0, sizeof(raw));
        bool got_hw_rng = false;
        if (R_SUCCEEDED(psInit())) {
            if (R_SUCCEEDED(PS_GenerateRandomBytes(raw.hw_rng, sizeof(raw.hw_rng)))) {
                got_hw_rng = true;
            }
            psExit();
        }
        if (!got_hw_rng && R_SUCCEEDED(sslcInit(0))) {
            if (R_SUCCEEDED(sslcGenerateRandomData(raw.hw_rng, sizeof(raw.hw_rng)))) {
                got_hw_rng = true;
            }
            sslcExit();
        }
        if (!got_hw_rng) {
            return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        }

        raw.t1 = svcGetSystemTick();
        raw.t2 = osGetTime();
        raw.ip = (uint32_t)gethostid();
        raw.ctr = ++ctr;
        raw.stack_addr = (uintptr_t)&raw;

        mbedtls_sha256((const unsigned char *)&raw, sizeof(raw), seed, 0);
        size_t take = std::min(len, sizeof(seed));
        std::memcpy(output, seed, take);
        *olen = take;
        mbedtls_platform_zeroize(&raw, sizeof(raw));
        mbedtls_platform_zeroize(seed, sizeof(seed));
        return 0;
    }

    struct TlsClient {
        BioCtx bio;
        mbedtls_ssl_context ssl;
        mbedtls_ssl_config conf;
        mbedtls_ctr_drbg_context ctrDrbg;
        mbedtls_entropy_context entropy;
        mbedtls_x509_crt caChain;
        bool initialized;

        TlsClient() : initialized(false) {
            bio.sock = -1;
            bio.allowBCancel = false;
            bio.cancelledByUser = false;
            bio.nonBlockOnly = false;
            bio.rxPos = 0;
            bio.rxLen = 0;
        }

        ~TlsClient() { Close(); }

        void Close() {
            if (initialized) {
                mbedtls_ssl_close_notify(&ssl);
                mbedtls_ssl_free(&ssl);
                mbedtls_ssl_config_free(&conf);
                mbedtls_ctr_drbg_free(&ctrDrbg);
                mbedtls_entropy_free(&entropy);
                mbedtls_x509_crt_free(&caChain);
                initialized = false;
            }
            if (bio.sock >= 0) {
                close(bio.sock);
                bio.sock = -1;
            }
            bio.rxPos = 0;
            bio.rxLen = 0;
        }

        bool Connect(const std::string &host, uint16_t port, bool allowBCancel, std::string &err) {
            Close();
            bio.allowBCancel = allowBCancel;
            bio.cancelledByUser = false;
            int sock = TcpConnectTimeout(host, port, 10000, allowBCancel, err);
            if (sock < 0) return false;
            bio.sock = sock;

            mbedtls_ssl_init(&ssl);
            mbedtls_ssl_config_init(&conf);
            mbedtls_ctr_drbg_init(&ctrDrbg);
            mbedtls_entropy_init(&entropy);
            mbedtls_x509_crt_init(&caChain);
            initialized = true;

            static const mbedtls_ecp_group_id kFastCurves[] = {
                MBEDTLS_ECP_DP_CURVE25519,
                MBEDTLS_ECP_DP_SECP256R1,
                MBEDTLS_ECP_DP_SECP384R1,
                MBEDTLS_ECP_DP_NONE
            };

            int crtRet = mbedtls_x509_crt_parse(
                &caChain,
                (const unsigned char *)kGitHubCaBundlePem,
                sizeof(kGitHubCaBundlePem));
            if (crtRet < 0) {
                err = "CA bundle parse failed";
                Close();
                return false;
            }

            mbedtls_entropy_add_source(&entropy, Entropy3ds, nullptr, 32, MBEDTLS_ENTROPY_SOURCE_STRONG);
            if (mbedtls_ctr_drbg_seed(&ctrDrbg, mbedtls_entropy_func, &entropy,
                                      (const unsigned char *)"3ds_upd", 7) != 0) {
                err = "TLS RNG seed failed";
                Close();
                return false;
            }

            if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                            MBEDTLS_SSL_TRANSPORT_STREAM,
                                            MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
                err = "TLS config failed";
                Close();
                return false;
            }

            static const int kFastCiphers[] = {
#ifdef MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256
                MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
#endif
#ifdef MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256
                MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
#endif
#ifdef MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256
                MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
#endif
#ifdef MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256
                MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
#endif
#ifdef MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384
                MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
#endif
#ifdef MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384
                MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
#endif
                0
            };
            if (kFastCiphers[0] != 0) {
                mbedtls_ssl_conf_ciphersuites(&conf, kFastCiphers);
            }
            mbedtls_ssl_conf_curves(&conf, kFastCurves);
            mbedtls_ssl_conf_ca_chain(&conf, &caChain, nullptr);
            mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
            mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &ctrDrbg);

            if (mbedtls_ssl_setup(&ssl, &conf) != 0) {
                err = "TLS setup failed";
                Close();
                return false;
            }
            mbedtls_ssl_set_hostname(&ssl, host.c_str());
            mbedtls_ssl_set_bio(&ssl, &bio, BioSend, BioRecv, nullptr);

            int hs = 0;
            while ((hs = mbedtls_ssl_handshake(&ssl)) != 0) {
                if (hs != MBEDTLS_ERR_SSL_WANT_READ && hs != MBEDTLS_ERR_SSL_WANT_WRITE) {
                    if (bio.cancelledByUser) {
                        err = "Cancelled by user";
                    } else if (hs == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
                        uint32_t vres = mbedtls_ssl_get_verify_result(&ssl);
                        char hbuf[48];
                        std::snprintf(hbuf, sizeof(hbuf), "TLS cert verify failed (0x%X)", (unsigned)vres);
                        err = hbuf;
                    } else {
                        char hbuf[48];
                        std::snprintf(hbuf, sizeof(hbuf), "TLS handshake failed (-0x%X)", (unsigned)(-hs));
                        err = hbuf;
                    }
                    Close();
                    return false;
                }
            }
            return true;
        }

        bool WriteAll(const char *data, size_t len, std::string &err) {
            size_t sent = 0;
            while (sent < len) {
                int r = mbedtls_ssl_write(&ssl, (const unsigned char *)data + sent, len - sent);
                if (r > 0) {
                    sent += (size_t)r;
                } else if (r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_WANT_READ) {
                    continue;
                } else {
                    err = bio.cancelledByUser ? "Cancelled by user" : "TLS write failed";
                    return false;
                }
            }
            return true;
        }

        int ReadSome(uint8_t *buf, size_t cap, std::string &err) {
            while (true) {
                int r = mbedtls_ssl_read(&ssl, buf, cap);
                if (r > 0) return r;
                if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
                if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
                err = bio.cancelledByUser ? "Cancelled by user" : "TLS read failed";
                return -1;
            }
        }

        int ReadSomeNonBlock(uint8_t *buf, size_t cap, std::string &err) {
            int r = mbedtls_ssl_read(&ssl, buf, cap);
            if (r > 0) return r;
            if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return -2;
            err = bio.cancelledByUser ? "Cancelled by user" : "TLS read failed";
            return -1;
        }

        bool HasBufferedData() const {
            return (bio.rxPos < bio.rxLen) ||
                   (initialized && mbedtls_ssl_get_bytes_avail(&ssl) > 0);
        }

        int Sock() const { return bio.sock; }

        void SetNonBlockOnly(bool nb) { bio.nonBlockOnly = nb; }

        std::string ShortCipherName() const {
            if (!initialized) return "";
            const char *cs = mbedtls_ssl_get_ciphersuite(&ssl);
            if (!cs) return "";
            if (std::strstr(cs, "CHACHA20")) return "ChaCha20";
            if (std::strstr(cs, "AES-128-GCM") || std::strstr(cs, "AES_128_GCM")) return "AES128-GCM";
            if (std::strstr(cs, "AES-256-GCM") || std::strstr(cs, "AES_256_GCM")) return "AES256-GCM";
            if (std::strstr(cs, "AES-128")) return "AES128";
            if (std::strstr(cs, "AES-256")) return "AES256";
            return std::string(cs);
        }
    };

    // -------------------------------------------------------------------------
    // HTTPS URL parser & GET client (with redirect + chunked support)
    // -------------------------------------------------------------------------

    struct ParsedUrl {
        std::string host;
        uint16_t port;
        std::string path;
    };

    static bool IsAllowedUpdateHost(const std::string &host)
    {
        std::string h = ToLowerAscii(host);
        if (h == "api.github.com" || h == "github.com") {
            return true;
        }
        const std::string ghUserSuffix = ".githubusercontent.com";
        if (h.size() > ghUserSuffix.size() &&
            h.compare(h.size() - ghUserSuffix.size(), ghUserSuffix.size(), ghUserSuffix) == 0) {
            char before = h[h.size() - ghUserSuffix.size() - 1];
            if (before != '.') {
                return true;
            }
        }
        return false;
    }

    static bool ParseHttpsUrl(const std::string &url, ParsedUrl &out)
    {
        const std::string prefix = "https://";
        if (url.size() <= prefix.size() || url.compare(0, prefix.size(), prefix) != 0) {
            return false;
        }
        for (size_t i = 0; i < url.size(); ++i) {
            unsigned char ch = (unsigned char)url[i];
            if (ch <= 0x20 || ch >= 0x7F) {
                return false;
            }
        }
        size_t hostStart = prefix.size();
        size_t slashPos = url.find('/', hostStart);
        std::string hostPort = (slashPos == std::string::npos)
            ? url.substr(hostStart)
            : url.substr(hostStart, slashPos - hostStart);
        out.path = (slashPos == std::string::npos) ? "/" : url.substr(slashPos);
        out.port = 443;
        size_t colonPos = hostPort.rfind(':');
        if (colonPos != std::string::npos) {
            out.host = hostPort.substr(0, colonPos);
            int p = std::atoi(hostPort.substr(colonPos + 1).c_str());
            if (p <= 0 || p > 65535) return false;
            out.port = (uint16_t)p;
        } else {
            out.host = hostPort;
        }
        return !out.host.empty() && IsAllowedUpdateHost(out.host);
    }

    struct HttpHeaderInfo {
        int statusCode;
        bool chunked;
        int64_t contentLength;
        int64_t contentRangeTotal;
        std::string location;
    };

    static bool ParseHttpHeaders(const std::string &hdrBlock, HttpHeaderInfo &info)
    {
        info.statusCode = 0;
        info.chunked = false;
        info.contentLength = -1;
        info.contentRangeTotal = -1;
        info.location.clear();

        size_t lineEnd = hdrBlock.find("\r\n");
        std::string statusLine = (lineEnd == std::string::npos) ? hdrBlock : hdrBlock.substr(0, lineEnd);
        size_t sp1 = statusLine.find(' ');
        if (sp1 == std::string::npos) return false;
        info.statusCode = std::atoi(statusLine.c_str() + sp1 + 1);

        size_t pos = (lineEnd == std::string::npos) ? hdrBlock.size() : lineEnd + 2;
        while (pos < hdrBlock.size()) {
            size_t next = hdrBlock.find("\r\n", pos);
            std::string line = (next == std::string::npos)
                ? hdrBlock.substr(pos)
                : hdrBlock.substr(pos, next - pos);
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string k = ToLowerAscii(line.substr(0, colon));
                std::string v = line.substr(colon + 1);
                size_t firstNonWs = v.find_first_not_of(" \t");
                if (firstNonWs != std::string::npos) v = v.substr(firstNonWs);
                else v.clear();

                if (k == "location") {
                    info.location = v;
                } else if (k == "content-length") {
                    info.contentLength = std::strtoll(v.c_str(), nullptr, 10);
                } else if (k == "content-range") {
                    size_t slash = v.rfind('/');
                    if (slash != std::string::npos && slash + 1 < v.size() && v[slash + 1] != '*') {
                        info.contentRangeTotal = std::strtoll(v.c_str() + slash + 1, nullptr, 10);
                    }
                } else if (k == "transfer-encoding") {
                    if (ToLowerAscii(v).find("chunked") != std::string::npos) {
                        info.chunked = true;
                    }
                }
            }
            if (next == std::string::npos) break;
            pos = next + 2;
        }
        return info.statusCode > 0;
    }

    template <typename SinkFn>
    static bool HttpsGetStream(const std::string &initialUrl, const char *acceptHeader,
                               bool allowBCancel, SinkFn onData,
                               int64_t &outContentLength, std::string &err)
    {
        std::string curUrl = initialUrl;
        outContentLength = -1;

        for (int hop = 0; hop <= kMaxRedirects; ++hop) {
            ParsedUrl pu;
            if (!ParseHttpsUrl(curUrl, pu)) {
                err = "Invalid HTTPS URL";
                return false;
            }

            std::unique_ptr<TlsClient> tls(new TlsClient());
            if (!tls->Connect(pu.host, pu.port, allowBCancel, err)) {
                return false;
            }

            std::string req = "GET " + pu.path + " HTTP/1.1\r\n"
                              "Host: " + pu.host + "\r\n"
                              "User-Agent: 3ds-ocr-plugin/1.0\r\n"
                              "Accept: " + std::string(acceptHeader) + "\r\n"
                              "Accept-Encoding: identity\r\n"
                              "Connection: close\r\n\r\n";
            if (!tls->WriteAll(req.data(), req.size(), err)) {
                return false;
            }

            std::string hdrBuf;
            hdrBuf.reserve(2048);
            std::vector<uint8_t> ioBuf(16384);
            size_t hdrEnd = std::string::npos;

            while (hdrEnd == std::string::npos) {
                int r = tls->ReadSome(ioBuf.data(), ioBuf.size(), err);
                if (r < 0) return false;
                if (r == 0) {
                    err = "Unexpected EOF in HTTP headers";
                    return false;
                }
                hdrBuf.append((const char *)ioBuf.data(), (size_t)r);
                hdrEnd = hdrBuf.find("\r\n\r\n");
                if (hdrBuf.size() > 32768 && hdrEnd == std::string::npos) {
                    err = "HTTP headers too large";
                    return false;
                }
            }

            HttpHeaderInfo hinfo;
            if (!ParseHttpHeaders(hdrBuf.substr(0, hdrEnd), hinfo)) {
                err = "Malformed HTTP response";
                return false;
            }

            if (hinfo.statusCode == 301 || hinfo.statusCode == 302 ||
                hinfo.statusCode == 303 || hinfo.statusCode == 307 || hinfo.statusCode == 308) {
                if (hinfo.location.empty()) {
                    err = "Redirect missing Location header";
                    return false;
                }
                if (hinfo.location.compare(0, 8, "https://") == 0) {
                    curUrl = hinfo.location;
                } else if (hinfo.location[0] == '/') {
                    curUrl = "https://" + pu.host + hinfo.location;
                } else {
                    err = "Unsupported redirect URL";
                    return false;
                }
                continue;
            }

            if (hinfo.statusCode < 200 || hinfo.statusCode >= 300) {
                char ebuf[48];
                std::snprintf(ebuf, sizeof(ebuf), "GitHub HTTP %d", hinfo.statusCode);
                err = ebuf;
                return false;
            }

            outContentLength = hinfo.contentLength;
            std::string leftover = hdrBuf.substr(hdrEnd + 4);
            hdrBuf.clear();

            if (!hinfo.chunked) {
                int64_t totalRead = 0;
                if (!leftover.empty()) {
                    if (!onData((const uint8_t *)leftover.data(), leftover.size(), hinfo.contentLength)) {
                        if (err.empty()) err = "Write/parse aborted";
                        return false;
                    }
                    totalRead += (int64_t)leftover.size();
                    leftover.clear();
                }
                while (hinfo.contentLength < 0 || totalRead < hinfo.contentLength) {
                    int r = tls->ReadSome(ioBuf.data(), ioBuf.size(), err);
                    if (r < 0) return false;
                    if (r == 0) break;
                    if (!onData(ioBuf.data(), (size_t)r, hinfo.contentLength)) {
                        if (err.empty()) err = "Write/parse aborted";
                        return false;
                    }
                    totalRead += r;
                }
                if (hinfo.contentLength >= 0 && totalRead < hinfo.contentLength) {
                    err = "Incomplete download";
                    return false;
                }
                return true;
            } else {
                // Chunked transfer decoding
                std::string cbuf = leftover;
                leftover.clear();
                size_t curPos = 0;
                bool done = false;

                auto ensureBytes = [&](size_t need) -> bool {
                    while (cbuf.size() - curPos < need) {
                        if (curPos > 4096) {
                            cbuf.erase(0, curPos);
                            curPos = 0;
                        }
                        int r = tls->ReadSome(ioBuf.data(), ioBuf.size(), err);
                        if (r <= 0) return false;
                        cbuf.append((const char *)ioBuf.data(), (size_t)r);
                    }
                    return true;
                };

                while (!done) {
                    size_t crlf = std::string::npos;
                    while ((crlf = cbuf.find("\r\n", curPos)) == std::string::npos) {
                        if (cbuf.size() - curPos > 128) {
                            err = "Chunk header line too long";
                            return false;
                        }
                        if (curPos > 4096) {
                            cbuf.erase(0, curPos);
                            curPos = 0;
                        }
                        int r = tls->ReadSome(ioBuf.data(), ioBuf.size(), err);
                        if (r <= 0) {
                            if (err.empty()) err = "Incomplete chunked stream";
                            return false;
                        }
                        cbuf.append((const char *)ioBuf.data(), (size_t)r);
                    }
                    std::string sizeLine = cbuf.substr(curPos, crlf - curPos);
                    size_t semi = sizeLine.find(';');
                    if (semi != std::string::npos) sizeLine.resize(semi);
                    char *endPtr = nullptr;
                    uint64_t chunkLen = std::strtoull(sizeLine.c_str(), &endPtr, 16);
                    if (endPtr == sizeLine.c_str()) {
                        err = "Malformed chunk size";
                        return false;
                    }
                    while (*endPtr == ' ' || *endPtr == '\t') ++endPtr;
                    if (*endPtr != '\0') {
                        err = "Malformed chunk size";
                        return false;
                    }
                    curPos = crlf + 2;

                    if (chunkLen == 0) {
                        done = true;
                        break;
                    }
                    while (chunkLen > 0) {
                        if (cbuf.size() == curPos) {
                            cbuf.clear();
                            curPos = 0;
                            int r = tls->ReadSome(ioBuf.data(), ioBuf.size(), err);
                            if (r <= 0) {
                                if (err.empty()) err = "Truncated chunk";
                                return false;
                            }
                            cbuf.append((const char *)ioBuf.data(), (size_t)r);
                        }
                        size_t avail = cbuf.size() - curPos;
                        size_t take = (size_t)std::min<uint64_t>(chunkLen, avail);
                        if (!onData((const uint8_t *)cbuf.data() + curPos, take, -1)) {
                            if (err.empty()) err = "Write/parse aborted";
                            return false;
                        }
                        curPos += take;
                        chunkLen -= take;
                    }
                    if (!ensureBytes(2)) {
                        if (err.empty()) err = "Missing chunk CRLF";
                        return false;
                    }
                    if (cbuf[curPos] != '\r' || cbuf[curPos + 1] != '\n') {
                        err = "Malformed chunk terminator";
                        return false;
                    }
                    curPos += 2;
                }
                return true;
            }
        }
        err = "Too many HTTP redirects";
        return false;
    }

    static bool HttpsGetToString(const std::string &url, std::string &outBody, std::string &err,
                                 size_t maxBytes = 262144)
    {
        outBody.clear();
        int64_t clen = -1;
        bool overflow = false;
        bool ok = HttpsGetStream(
            url, "application/vnd.github+json", true,
            [&](const uint8_t *data, size_t len, int64_t) -> bool {
                if (outBody.size() + len > maxBytes) {
                    overflow = true;
                    return false;
                }
                outBody.append((const char *)data, len);
                return true;
            },
            clen, err);
        if (overflow) err = "GitHub API response too large";
        return ok && !overflow;
    }

    static bool OpenHttpsRangeRequest(const std::string &initialUrl,
                                      uint64_t rangeStart, uint64_t rangeEnd,
                                      bool followRedirects,
                                      std::unique_ptr<TlsClient> &outTls,
                                      HttpHeaderInfo &outHdr,
                                      std::string &outLeftover,
                                      std::string &outFinalUrl,
                                      std::string &err)
    {
        std::string curUrl = initialUrl;
        int maxHops = followRedirects ? kMaxRedirects : 0;
        std::vector<uint8_t> ioBuf(16384);

        for (int hop = 0; hop <= maxHops; ++hop) {
            ParsedUrl pu;
            if (!ParseHttpsUrl(curUrl, pu)) {
                err = "Invalid HTTPS URL";
                return false;
            }
            std::unique_ptr<TlsClient> tls(new TlsClient());
            if (!tls->Connect(pu.host, pu.port, true, err)) {
                return false;
            }

            std::string req = "GET " + pu.path + " HTTP/1.1\r\n"
                              "Host: " + pu.host + "\r\n"
                              "User-Agent: 3ds-ocr-plugin/1.0\r\n"
                              "Accept: */*\r\n"
                              "Accept-Encoding: identity\r\n"
                              "Range: bytes=" + std::to_string(rangeStart) + "-" + std::to_string(rangeEnd) + "\r\n"
                              "Connection: close\r\n\r\n";
            if (!tls->WriteAll(req.data(), req.size(), err)) {
                return false;
            }

            std::string hdrBuf;
            hdrBuf.reserve(2048);
            size_t hdrEnd = std::string::npos;
            while (hdrEnd == std::string::npos) {
                int r = tls->ReadSome(ioBuf.data(), ioBuf.size(), err);
                if (r < 0) return false;
                if (r == 0) {
                    err = "Unexpected EOF in HTTP headers";
                    return false;
                }
                hdrBuf.append((const char *)ioBuf.data(), (size_t)r);
                hdrEnd = hdrBuf.find("\r\n\r\n");
                if (hdrBuf.size() > 32768 && hdrEnd == std::string::npos) {
                    err = "HTTP headers too large";
                    return false;
                }
            }

            if (!ParseHttpHeaders(hdrBuf.substr(0, hdrEnd), outHdr)) {
                err = "Malformed HTTP response";
                return false;
            }

            if (outHdr.statusCode == 301 || outHdr.statusCode == 302 ||
                outHdr.statusCode == 303 || outHdr.statusCode == 307 || outHdr.statusCode == 308) {
                if (!followRedirects || outHdr.location.empty()) {
                    err = "Unexpected redirect on Range request";
                    return false;
                }
                if (outHdr.location.compare(0, 8, "https://") == 0) {
                    curUrl = outHdr.location;
                } else if (outHdr.location[0] == '/') {
                    curUrl = "https://" + pu.host + outHdr.location;
                } else {
                    err = "Unsupported redirect URL";
                    return false;
                }
                continue;
            }

            if (outHdr.statusCode != 200 && outHdr.statusCode != 206) {
                char ebuf[48];
                std::snprintf(ebuf, sizeof(ebuf), "GitHub HTTP %d", outHdr.statusCode);
                err = ebuf;
                return false;
            }

            outLeftover = hdrBuf.substr(hdrEnd + 4);
            outFinalUrl = curUrl;
            outTls = std::move(tls);
            return true;
        }
        err = "Too many HTTP redirects";
        return false;
    }

    static bool HttpsDownloadMultiRange(const std::string &url, const std::string &tmpPath,
                                        uint64_t expectedSize, const std::string &label,
                                        std::string &outSha256Hex, std::string &err)
    {
        outSha256Hex.clear();
        static const int kParts = 2;
        uint64_t chunk = expectedSize / kParts;
        uint64_t starts[kParts] = {0, chunk};
        uint64_t ends[kParts]   = {chunk - 1, expectedSize - 1};
        uint64_t want[kParts]   = {ends[0] - starts[0] + 1, ends[1] - starts[1] + 1};

        DrawStatusScreen("Downloading Update", label, "Connecting (2x streams)...", 0, true);

        std::unique_ptr<TlsClient> tls0;
        HttpHeaderInfo hdr0;
        std::string leftover0, finalUrl;
        if (!OpenHttpsRangeRequest(url, starts[0], ends[0], true, tls0, hdr0, leftover0, finalUrl, err)) {
            return false;
        }

        // If server returned 200 OK (Range unsupported), fall back to streaming the single connection
        if (hdr0.statusCode == 200) {
            File outFile;
            if (File::Open(outFile, tmpPath, File::WRITE | File::CREATE | File::TRUNCATE) != File::SUCCESS) {
                err = "Cannot create " + tmpPath;
                return false;
            }
            mbedtls_sha256_context shaCtx;
            mbedtls_sha256_init(&shaCtx);
            mbedtls_sha256_starts_ret(&shaCtx, 0);
            uint64_t downloaded = 0;
            u64 startTick = osGetTime();
            u64 lastDrawTick = 0;
            u64 lastCancelTick = 0;
            std::vector<uint8_t> writeBuf;
            writeBuf.reserve(131072);
            std::string cipher = tls0->ShortCipherName();

            auto pushData = [&](const uint8_t *d, size_t n) -> bool {
                if (n == 0) return true;
                if (writeBuf.size() + n > 131072) {
                    if (outFile.Write(writeBuf.data(), (u32)writeBuf.size()) != File::SUCCESS) {
                        err = "SD write failed";
                        return false;
                    }
                    writeBuf.clear();
                }
                writeBuf.insert(writeBuf.end(), d, d + n);
                mbedtls_sha256_update_ret(&shaCtx, d, n);
                if (downloaded == 0) startTick = osGetTime();
                downloaded += n;
                return true;
            };

            bool ok = pushData((const uint8_t *)leftover0.data(), leftover0.size());
            std::vector<uint8_t> ioBuf(16384);
            while (ok && downloaded < expectedSize) {
                u64 now = osGetTime();
                if (now - lastCancelTick >= 150) {
                    lastCancelTick = now;
                    Controller::Update();
                    if (Controller::GetKeysPressed() & Key::B) {
                        err = "Cancelled by user";
                        ok = false;
                        break;
                    }
                }
                int r = tls0->ReadSome(ioBuf.data(), ioBuf.size(), err);
                if (r < 0) { ok = false; break; }
                if (r == 0) break;
                ok = pushData(ioBuf.data(), (size_t)r);
                if (ok && now - lastDrawTick >= 400) {
                    lastDrawTick = now;
                    int pct = (int)((downloaded * 100ULL) / expectedSize);
                    std::string prog = FormatBytes(downloaded) + " / " + FormatBytes(expectedSize);
                    u64 elapsedMs = (now > startTick) ? (now - startTick) : 1;
                    if (elapsedMs >= 500 && downloaded > 0) {
                        prog += " (" + FormatBytes((downloaded * 1000ULL) / elapsedMs) + "/s";
                        if (!cipher.empty()) prog += ", " + cipher;
                        prog += ")";
                    }
                    DrawStatusScreen("Downloading Update", label, prog, pct, true);
                }
            }
            if (ok && !writeBuf.empty()) {
                if (outFile.Write(writeBuf.data(), (u32)writeBuf.size()) != File::SUCCESS) {
                    err = "SD write failed";
                    ok = false;
                }
            }
            outFile.Flush();
            outFile.Close();
            if (!ok || downloaded != expectedSize) {
                mbedtls_sha256_free(&shaCtx);
                if (err.empty()) err = "Incomplete download";
                File::Remove(tmpPath);
                return false;
            }
            uint8_t digest[SHA256_DIGEST_SIZE];
            mbedtls_sha256_finish_ret(&shaCtx, digest);
            mbedtls_sha256_free(&shaCtx);
            static const char kHex[] = "0123456789abcdef";
            outSha256Hex.reserve(SHA256_DIGEST_SIZE * 2);
            for (size_t i = 0; i < SHA256_DIGEST_SIZE; ++i) {
                outSha256Hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
                outSha256Hex.push_back(kHex[digest[i] & 0xF]);
            }
            DrawStatusScreen("Downloading Update", label, FormatBytes(downloaded) + " complete", 100, false);
            return true;
        }

        // 206 Partial Content: set up 3 parallel range workers
        if (hdr0.contentRangeTotal > 0 && (uint64_t)hdr0.contentRangeTotal != expectedSize) {
            err = "Unexpected Content-Range total";
            return false;
        }

        struct Worker {
            std::unique_ptr<TlsClient> tls;
            File file;
            std::string path;
            std::vector<uint8_t> wbuf;
            uint64_t got;
            uint64_t wantBytes;
            bool done;
        };

        Worker w[kParts];
        w[0].tls = std::move(tls0);
        w[0].path = tmpPath;
        w[0].wantBytes = want[0];
        w[0].got = 0;
        w[0].done = false;
        w[0].wbuf.reserve(262144);

        std::string leftovers[kParts];
        leftovers[0] = std::move(leftover0);

        auto cleanupWorkers = [&]() {
            for (int i = 0; i < kParts; ++i) {
                w[i].file.Close();
                if (!w[i].path.empty()) File::Remove(w[i].path);
            }
        };

        for (int i = 1; i < kParts; ++i) {
            w[i].path = tmpPath + ".p" + std::to_string(i);
            w[i].wantBytes = want[i];
            w[i].got = 0;
            w[i].done = false;
            w[i].wbuf.reserve(262144);

            HttpHeaderInfo hdrI;
            std::string dummyUrl;
            if (!OpenHttpsRangeRequest(finalUrl, starts[i], ends[i], false, w[i].tls, hdrI, leftovers[i], dummyUrl, err)) {
                cleanupWorkers();
                return false;
            }
            if (hdrI.statusCode != 206) {
                err = "Range request rejected on stream " + std::to_string(i);
                cleanupWorkers();
                return false;
            }
        }

        for (int i = 0; i < kParts; ++i) {
            if (File::Open(w[i].file, w[i].path, File::WRITE | File::CREATE | File::TRUNCATE) != File::SUCCESS) {
                err = "Cannot create " + w[i].path;
                cleanupWorkers();
                return false;
            }
            w[i].tls->SetNonBlockOnly(true);
        }

        mbedtls_sha256_context shaCtx;
        mbedtls_sha256_init(&shaCtx);
        mbedtls_sha256_starts_ret(&shaCtx, 0);

        auto flushWorker = [&](int idx) -> bool {
            if (w[idx].wbuf.empty()) return true;
            if (w[idx].file.Write(w[idx].wbuf.data(), (u32)w[idx].wbuf.size()) != File::SUCCESS) {
                err = "SD card write failed";
                return false;
            }
            w[idx].wbuf.clear();
            return true;
        };

        auto consumeWorkerData = [&](int idx, const uint8_t *d, size_t n) -> bool {
            if (n == 0) return true;
            uint64_t rem = w[idx].wantBytes - w[idx].got;
            if (n > rem) n = (size_t)rem;
            if (n == 0) return true;
            if (w[idx].wbuf.size() + n > 262144) {
                if (!flushWorker(idx)) return false;
            }
            w[idx].wbuf.insert(w[idx].wbuf.end(), d, d + n);
            if (idx == 0) {
                mbedtls_sha256_update_ret(&shaCtx, d, n);
            }
            w[idx].got += n;
            if (w[idx].got >= w[idx].wantBytes) {
                w[idx].done = true;
            }
            return true;
        };

        for (int i = 0; i < kParts; ++i) {
            if (!leftovers[i].empty()) {
                if (!consumeWorkerData(i, (const uint8_t *)leftovers[i].data(), leftovers[i].size())) {
                    mbedtls_sha256_free(&shaCtx);
                    cleanupWorkers();
                    return false;
                }
                leftovers[i].clear();
            }
        }

        std::string cipher = w[0].tls->ShortCipherName();
        u64 startTick = osGetTime();
        u64 lastDrawTick = 0;
        u64 lastCancelTick = 0;
        std::vector<uint8_t> ioBuf(16384);

        while (true) {
            u64 now = osGetTime();
            if (now - lastCancelTick >= 150) {
                lastCancelTick = now;
                Controller::Update();
                if (Controller::GetKeysPressed() & Key::B) {
                    mbedtls_sha256_free(&shaCtx);
                    cleanupWorkers();
                    err = "Cancelled by user";
                    return false;
                }
            }

            bool allDone = true;
            bool anyBuffered = false;
            for (int i = 0; i < kParts; ++i) {
                if (!w[i].done) {
                    allDone = false;
                    if (w[i].tls->HasBufferedData()) anyBuffered = true;
                }
            }
            if (allDone) break;

            if (!anyBuffered) {
                struct pollfd pfds[kParts];
                int pmap[kParts];
                int nfds = 0;
                for (int i = 0; i < kParts; ++i) {
                    if (!w[i].done) {
                        pfds[nfds].fd = w[i].tls->Sock();
                        pfds[nfds].events = POLLIN;
                        pfds[nfds].revents = 0;
                        pmap[nfds] = i;
                        ++nfds;
                    }
                }
                if (nfds > 0) {
                    int pr = poll(pfds, nfds, 80);
                    if (pr < 0 && errno != EINTR) {
                        mbedtls_sha256_free(&shaCtx);
                        cleanupWorkers();
                        err = "Network poll error";
                        return false;
                    }
                }
            }

            for (int i = 0; i < kParts; ++i) {
                while (!w[i].done) {
                    int r = w[i].tls->ReadSomeNonBlock(ioBuf.data(), ioBuf.size(), err);
                    if (r == -2) break; // WANT_READ / WANT_WRITE
                    if (r < 0) {
                        mbedtls_sha256_free(&shaCtx);
                        cleanupWorkers();
                        return false;
                    }
                    if (r == 0) {
                        if (w[i].got < w[i].wantBytes) {
                            mbedtls_sha256_free(&shaCtx);
                            cleanupWorkers();
                            err = "Incomplete range stream " + std::to_string(i);
                            return false;
                        }
                        w[i].done = true;
                        break;
                    }
                    if (!consumeWorkerData(i, ioBuf.data(), (size_t)r)) {
                        mbedtls_sha256_free(&shaCtx);
                        cleanupWorkers();
                        return false;
                    }
                }
            }

            now = osGetTime();
            if (now - lastDrawTick >= 400) {
                lastDrawTick = now;
                uint64_t totalGot = w[0].got + w[1].got;
                int pct = (int)((totalGot * 100ULL) / expectedSize);
                std::string prog = FormatBytes(totalGot) + " / " + FormatBytes(expectedSize);
                u64 elapsedMs = (now > startTick) ? (now - startTick) : 1;
                if (elapsedMs >= 500 && totalGot > 0) {
                    prog += " (" + FormatBytes((totalGot * 1000ULL) / elapsedMs) + "/s";
                    if (!cipher.empty()) prog += ", 2x " + cipher;
                    prog += ")";
                }
                DrawStatusScreen("Downloading Update", label, prog, pct, true);
            }
        }

        for (int i = 0; i < kParts; ++i) {
            if (!flushWorker(i)) {
                mbedtls_sha256_free(&shaCtx);
                cleanupWorkers();
                return false;
            }
            w[i].tls.reset();
        }
        w[1].file.Close();

        // Stitch .p1 and .p2 onto tmpPath while hashing them into shaCtx
        DrawStatusScreen("Verifying Update", label, "Combining & hashing...", 99, false);
        std::vector<uint8_t> stitchBuf(131072);
        for (int i = 1; i < kParts; ++i) {
            File partFile;
            if (File::Open(partFile, w[i].path, File::READ) != File::SUCCESS) {
                mbedtls_sha256_free(&shaCtx);
                cleanupWorkers();
                err = "Failed reading downloaded part";
                return false;
            }
            uint64_t rem = w[i].wantBytes;
            while (rem > 0) {
                u32 take = (u32)std::min<uint64_t>(rem, stitchBuf.size());
                if (partFile.Read(stitchBuf.data(), take) != File::SUCCESS ||
                    w[0].file.Write(stitchBuf.data(), take) != File::SUCCESS) {
                    partFile.Close();
                    mbedtls_sha256_free(&shaCtx);
                    cleanupWorkers();
                    err = "Failed combining downloaded parts";
                    return false;
                }
                mbedtls_sha256_update_ret(&shaCtx, stitchBuf.data(), take);
                rem -= take;
            }
            partFile.Close();
            File::Remove(w[i].path);
        }

        w[0].file.Flush();
        w[0].file.Close();

        uint8_t digest[SHA256_DIGEST_SIZE];
        mbedtls_sha256_finish_ret(&shaCtx, digest);
        mbedtls_sha256_free(&shaCtx);
        static const char kHex[] = "0123456789abcdef";
        outSha256Hex.reserve(SHA256_DIGEST_SIZE * 2);
        for (size_t i = 0; i < SHA256_DIGEST_SIZE; ++i) {
            outSha256Hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
            outSha256Hex.push_back(kHex[digest[i] & 0xF]);
        }

        DrawStatusScreen("Downloading Update", label, FormatBytes(expectedSize) + " complete", 100, false);
        return true;
    }

    static bool HttpsDownloadToFile(const std::string &url, const std::string &tmpPath,
                                    uint64_t expectedSize, const std::string &label,
                                    std::string &outSha256Hex, std::string &err)
    {
        if (expectedSize >= 1024ULL * 1024ULL) {
            return HttpsDownloadMultiRange(url, tmpPath, expectedSize, label, outSha256Hex, err);
        }
        outSha256Hex.clear();
        File outFile;
        if (File::Open(outFile, tmpPath, File::WRITE | File::CREATE | File::TRUNCATE) != File::SUCCESS) {
            err = "Cannot create " + tmpPath;
            return false;
        }

        mbedtls_sha256_context shaCtx;
        mbedtls_sha256_init(&shaCtx);
        mbedtls_sha256_starts_ret(&shaCtx, 0);
        uint64_t downloaded = 0;
        u64 startTick = osGetTime();
        u64 lastDrawTick = 0;
        u64 lastCancelTick = 0;
        bool writeFailed = false;
        bool cancelled = false;
        int64_t clen = -1;

        static const size_t kWriteBufCap = 131072; // 128 KB RAM write buffer
        std::vector<uint8_t> writeBuf;
        writeBuf.reserve(kWriteBufCap);

        auto flushWriteBuf = [&]() -> bool {
            if (writeBuf.empty()) return true;
            if (outFile.Write(writeBuf.data(), (u32)writeBuf.size()) != File::SUCCESS) {
                writeFailed = true;
                return false;
            }
            writeBuf.clear();
            return true;
        };

        DrawStatusScreen("Downloading Update", label, "Connecting...", 0, true);

        bool ok = HttpsGetStream(
            url, "*/*", true,
            [&](const uint8_t *data, size_t len, int64_t hdrLen) -> bool {
                u64 now = osGetTime();
                if (now - lastCancelTick >= 150) {
                    lastCancelTick = now;
                    Controller::Update();
                    if (Controller::GetKeysPressed() & Key::B) {
                        cancelled = true;
                        return false;
                    }
                }
                if (len > 0) {
                    if (writeBuf.size() + len > kWriteBufCap) {
                        if (!flushWriteBuf()) return false;
                    }
                    if (len >= kWriteBufCap) {
                        if (outFile.Write(data, (u32)len) != File::SUCCESS) {
                            writeFailed = true;
                            return false;
                        }
                    } else {
                        writeBuf.insert(writeBuf.end(), data, data + len);
                    }
                    mbedtls_sha256_update_ret(&shaCtx, data, len);
                    if (downloaded == 0) startTick = now;
                    downloaded += len;
                }
                uint64_t total = (hdrLen > 0) ? (uint64_t)hdrLen : expectedSize;
                if (now - lastDrawTick >= 400) {
                    lastDrawTick = now;
                    int pct = (total > 0) ? (int)((downloaded * 100ULL) / total) : -1;
                    std::string prog = FormatBytes(downloaded);
                    if (total > 0) prog += " / " + FormatBytes(total);
                    u64 elapsedMs = (now > startTick) ? (now - startTick) : 1;
                    if (elapsedMs >= 500 && downloaded > 0) {
                        uint64_t bps = (downloaded * 1000ULL) / elapsedMs;
                        prog += " (" + FormatBytes(bps) + "/s)";
                    }
                    DrawStatusScreen("Downloading Update", label, prog, pct, true);
                }
                return true;
            },
            clen, err);

        if (ok && !flushWriteBuf()) {
            ok = false;
        }
        outFile.Flush();
        outFile.Close();
        if (cancelled) {
            mbedtls_sha256_free(&shaCtx);
            err = "Cancelled by user";
            File::Remove(tmpPath);
            return false;
        }
        if (writeFailed) {
            mbedtls_sha256_free(&shaCtx);
            err = "SD card write failed (disk full?)";
            File::Remove(tmpPath);
            return false;
        }
        if (!ok) {
            mbedtls_sha256_free(&shaCtx);
            File::Remove(tmpPath);
            return false;
        }
        if (expectedSize > 0 && downloaded != expectedSize) {
            mbedtls_sha256_free(&shaCtx);
            err = "Downloaded size mismatch (" + std::to_string(downloaded) +
                  " vs expected " + std::to_string(expectedSize) + ")";
            File::Remove(tmpPath);
            return false;
        }

        uint8_t digest[SHA256_DIGEST_SIZE];
        mbedtls_sha256_finish_ret(&shaCtx, digest);
        mbedtls_sha256_free(&shaCtx);
        static const char kHex[] = "0123456789abcdef";
        outSha256Hex.reserve(SHA256_DIGEST_SIZE * 2);
        for (size_t i = 0; i < SHA256_DIGEST_SIZE; ++i) {
            outSha256Hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
            outSha256Hex.push_back(kHex[digest[i] & 0xF]);
        }

        DrawStatusScreen("Downloading Update", label, FormatBytes(downloaded) + " complete", 100, false);
        return true;
    }

    // -------------------------------------------------------------------------
    // Minimal JSON helpers for GitHub Releases & Commits API
    // -------------------------------------------------------------------------

    static size_t SkipWs(const std::string &s, size_t p)
    {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
        return p;
    }

    static bool ParseJsonString(const std::string &s, size_t &p, std::string &out)
    {
        out.clear();
        p = SkipWs(s, p);
        if (p >= s.size() || s[p] != '"') return false;
        ++p;
        while (p < s.size()) {
            char c = s[p++];
            if (c == '"') return true;
            if (c == '\\' && p < s.size()) {
                char e = s[p++];
                switch (e) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u':
                        if (p + 4 <= s.size()) p += 4;
                        break;
                    default:   out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    static size_t FindMatchingEnd(const std::string &s, size_t openPos, char openCh, char closeCh)
    {
        if (openPos >= s.size() || s[openPos] != openCh) return std::string::npos;
        int depth = 0;
        bool inStr = false;
        for (size_t i = openPos; i < s.size(); ++i) {
            char c = s[i];
            if (inStr) {
                if (c == '\\') { ++i; continue; }
                if (c == '"') inStr = false;
            } else {
                if (c == '"') inStr = true;
                else if (c == openCh) ++depth;
                else if (c == closeCh) {
                    --depth;
                    if (depth == 0) return i;
                }
            }
        }
        return std::string::npos;
    }

    static size_t SkipJsonValue(const std::string &s, size_t p)
    {
        p = SkipWs(s, p);
        if (p >= s.size()) return p;
        char c = s[p];
        if (c == '"') {
            std::string dummy;
            ParseJsonString(s, p, dummy);
            return p;
        }
        if (c == '{') {
            size_t end = FindMatchingEnd(s, p, '{', '}');
            return (end == std::string::npos) ? s.size() : end + 1;
        }
        if (c == '[') {
            size_t end = FindMatchingEnd(s, p, '[', ']');
            return (end == std::string::npos) ? s.size() : end + 1;
        }
        while (p < s.size() && s[p] != ',' && s[p] != '}' && s[p] != ']' &&
               s[p] != ' ' && s[p] != '\r' && s[p] != '\n' && s[p] != '\t') {
            ++p;
        }
        return p;
    }

    // Find top-level field inside a JSON object [objStart..objEnd]
    static bool FindTopLevelField(const std::string &s, size_t objStart, size_t objEnd,
                                  const char *key, size_t &valStart)
    {
        size_t p = SkipWs(s, objStart + 1);
        while (p < objEnd) {
            p = SkipWs(s, p);
            if (p >= objEnd || s[p] == '}') break;
            if (s[p] == ',') { ++p; continue; }
            std::string k;
            if (!ParseJsonString(s, p, k)) break;
            p = SkipWs(s, p);
            if (p >= objEnd || s[p] != ':') break;
            p = SkipWs(s, p + 1);
            if (k == key) {
                valStart = p;
                return true;
            }
            p = SkipJsonValue(s, p);
        }
        return false;
    }

    static bool GetObjString(const std::string &s, size_t objStart, size_t objEnd,
                             const char *key, std::string &out)
    {
        size_t vs = 0;
        if (!FindTopLevelField(s, objStart, objEnd, key, vs)) return false;
        return ParseJsonString(s, vs, out);
    }

    static bool GetObjBool(const std::string &s, size_t objStart, size_t objEnd,
                           const char *key, bool defVal)
    {
        size_t vs = 0;
        if (!FindTopLevelField(s, objStart, objEnd, key, vs)) return defVal;
        if (s.compare(vs, 4, "true") == 0) return true;
        if (s.compare(vs, 5, "false") == 0) return false;
        return defVal;
    }

    static uint64_t GetObjUint64(const std::string &s, size_t objStart, size_t objEnd,
                                 const char *key, uint64_t defVal = 0)
    {
        size_t vs = 0;
        if (!FindTopLevelField(s, objStart, objEnd, key, vs)) return defVal;
        return std::strtoull(s.c_str() + vs, nullptr, 10);
    }

    // -------------------------------------------------------------------------
    // Release & Asset Data Structures
    // -------------------------------------------------------------------------

    struct ReleaseAsset {
        std::string name;
        std::string downloadUrl;
        std::string updatedAt;
        uint64_t size;
    };

    struct ReleaseInfo {
        std::string tagName;
        std::string name;
        std::string publishedAt;
        bool prerelease;
        bool isMainFallback;
        std::vector<ReleaseAsset> assets;
    };

    static std::vector<ReleaseInfo> ParseReleasesJson(const std::string &json)
    {
        std::vector<ReleaseInfo> out;
        size_t arrStart = SkipWs(json, 0);
        if (arrStart >= json.size() || json[arrStart] != '[') return out;
        size_t arrEnd = FindMatchingEnd(json, arrStart, '[', ']');
        if (arrEnd == std::string::npos) return out;

        size_t p = SkipWs(json, arrStart + 1);
        while (p < arrEnd) {
            p = SkipWs(json, p);
            if (p >= arrEnd || json[p] == ']') break;
            if (json[p] == ',') { ++p; continue; }
            if (json[p] != '{') break;
            size_t objEnd = FindMatchingEnd(json, p, '{', '}');
            if (objEnd == std::string::npos) break;

            bool isDraft = GetObjBool(json, p, objEnd, "draft", false);
            if (!isDraft) {
                ReleaseInfo rel;
                rel.isMainFallback = false;
                rel.prerelease = GetObjBool(json, p, objEnd, "prerelease", false);
                GetObjString(json, p, objEnd, "tag_name", rel.tagName);
                GetObjString(json, p, objEnd, "name", rel.name);
                GetObjString(json, p, objEnd, "published_at", rel.publishedAt);

                size_t assetsVal = 0;
                if (FindTopLevelField(json, p, objEnd, "assets", assetsVal) &&
                    assetsVal < objEnd && json[assetsVal] == '[') {
                    size_t aEnd = FindMatchingEnd(json, assetsVal, '[', ']');
                    if (aEnd != std::string::npos && aEnd <= objEnd) {
                        size_t ap = SkipWs(json, assetsVal + 1);
                        while (ap < aEnd) {
                            ap = SkipWs(json, ap);
                            if (ap >= aEnd || json[ap] == ']') break;
                            if (json[ap] == ',') { ++ap; continue; }
                            if (json[ap] != '{') break;
                            size_t aoEnd = FindMatchingEnd(json, ap, '{', '}');
                            if (aoEnd == std::string::npos) break;

                            ReleaseAsset a;
                            a.size = GetObjUint64(json, ap, aoEnd, "size", 0);
                            GetObjString(json, ap, aoEnd, "name", a.name);
                            GetObjString(json, ap, aoEnd, "browser_download_url", a.downloadUrl);
                            GetObjString(json, ap, aoEnd, "updated_at", a.updatedAt);
                            if (!a.name.empty() && !a.downloadUrl.empty()) {
                                rel.assets.push_back(a);
                            }
                            ap = aoEnd + 1;
                        }
                    }
                }
                if (!rel.tagName.empty()) {
                    out.push_back(rel);
                }
            }
            p = objEnd + 1;
        }
        return out;
    }

    static const char *VariantDirName(const char *variantId)
    {
        if (!variantId) return "full";
        if (std::strcmp(variantId, "homebrew") == 0 || std::strcmp(variantId, "hb") == 0) return "homebrew";
        if (std::strcmp(variantId, "slim") == 0) return "slim";
        if (std::strcmp(variantId, "n3ds_offline") == 0) return "n3ds_offline";
        if (std::strcmp(variantId, "o3ds_offline") == 0) return "o3ds_offline";
        return "full";
    }

    static const ReleaseAsset *FindPluginAssetForVariant(const ReleaseInfo &rel, const char *variantId)
    {
        std::vector<std::string> candidates;
        if (std::strcmp(variantId, "slim") == 0) {
            candidates = {"default_slim.3gx", "slim_default.3gx", "slim.3gx"};
        } else if (std::strcmp(variantId, "homebrew") == 0 || std::strcmp(variantId, "hb") == 0) {
            candidates = {"default_hb.3gx", "homebrew_default.3gx", "homebrew.3gx", "hb.3gx"};
        } else if (std::strcmp(variantId, "n3ds_offline") == 0) {
            candidates = {"default_n3ds_offline.3gx", "n3ds_offline_default.3gx", "n3ds_offline.3gx"};
        } else if (std::strcmp(variantId, "o3ds_offline") == 0) {
            candidates = {"default_o3ds_offline.3gx", "o3ds_offline_default.3gx", "o3ds_offline.3gx"};
        } else {
            candidates = {"default_full.3gx", "full_default.3gx", "full.3gx", "default.3gx"};
        }

        for (size_t c = 0; c < candidates.size(); ++c) {
            for (size_t i = 0; i < rel.assets.size(); ++i) {
                if (ToLowerAscii(rel.assets[i].name) == candidates[c]) {
                    return &rel.assets[i];
                }
            }
        }
        return nullptr;
    }

    static bool IsSafeBasename(const std::string &name)
    {
        if (name.empty() || name[0] == '.' || name.find("..") != std::string::npos) {
            return false;
        }
        for (size_t i = 0; i < name.size(); ++i) {
            unsigned char c = (unsigned char)name[i];
            bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            if (!ok) return false;
        }
        return true;
    }

    static bool IsResourceAssetName(const std::string &name)
    {
        if (!IsSafeBasename(name)) return false;
        std::string lower = ToLowerAscii(name);
        if (EndsWithNoCase(lower, ".3gx")) return false;
        if (lower == "user_param.bin" || lower == "sha256sums.txt") return false;
        for (size_t i = 0; i < sizeof(kKnownOfflineFiles) / sizeof(kKnownOfflineFiles[0]); ++i) {
            if (lower == kKnownOfflineFiles[i]) return true;
        }
        return EndsWithNoCase(lower, ".bin") ||
               EndsWithNoCase(lower, ".tsv") ||
               EndsWithNoCase(lower, ".json") ||
               EndsWithNoCase(lower, ".ttf");
    }

    static bool FetchReleaseChecksums(const ReleaseInfo &rel,
                                      std::map<std::string, std::string> &outHashes,
                                      bool &outManifestFound,
                                      std::string &err)
    {
        outHashes.clear();
        outManifestFound = false;
        const ReleaseAsset *sumAsset = nullptr;
        for (size_t i = 0; i < rel.assets.size(); ++i) {
            if (ToLowerAscii(rel.assets[i].name) == "sha256sums.txt") {
                sumAsset = &rel.assets[i];
                break;
            }
        }
        if (!sumAsset) {
            return true;
        }
        outManifestFound = true;
        std::string body;
        if (!HttpsGetToString(sumAsset->downloadUrl, body, err, 65536)) {
            err = "Failed to download SHA256SUMS.txt: " + err;
            return false;
        }
        size_t pos = 0;
        while (pos < body.size()) {
            size_t nl = body.find('\n', pos);
            std::string line = (nl == std::string::npos) ? body.substr(pos) : body.substr(pos, nl - pos);
            pos = (nl == std::string::npos) ? body.size() : nl + 1;
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
                line.pop_back();
            }
            if (line.size() < 66) continue;
            std::string hex = ToLowerAscii(line.substr(0, 64));
            bool validHex = true;
            for (size_t j = 0; j < 64; ++j) {
                char c = hex[j];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                    validHex = false;
                    break;
                }
            }
            if (!validHex) continue;
            size_t fnameStart = 64;
            while (fnameStart < line.size() && (line[fnameStart] == ' ' || line[fnameStart] == '\t' || line[fnameStart] == '*')) {
                ++fnameStart;
            }
            if (fnameStart >= line.size()) continue;
            std::string fname = line.substr(fnameStart);
            outHashes[ToLowerAscii(fname)] = hex;
        }
        return !outHashes.empty();
    }

    static bool VerifyAssetChecksum(const std::string &assetName,
                                    const std::string &actualHex,
                                    const std::map<std::string, std::string> &hashes,
                                    bool manifestFound,
                                    std::string &err)
    {
        if (!manifestFound) {
            return true;
        }
        std::map<std::string, std::string>::const_iterator it = hashes.find(ToLowerAscii(assetName));
        if (it == hashes.end()) {
            err = "Asset '" + assetName + "' missing from SHA256SUMS.txt";
            return false;
        }
        if (it->second != actualHex) {
            err = "SHA-256 mismatch for '" + assetName + "'";
            return false;
        }
        return true;
    }

    static std::vector<const ReleaseAsset *> CollectResourceAssets(const ReleaseInfo &rel)
    {
        std::vector<const ReleaseAsset *> out;
        for (size_t i = 0; i < rel.assets.size(); ++i) {
            if (IsResourceAssetName(rel.assets[i].name)) {
                out.push_back(&rel.assets[i]);
            }
        }
        return out;
    }

    static bool FetchMainFallbackRelease(const Config &cfg, ReleaseInfo &outRel, std::string &err)
    {
        std::string apiUrl = std::string("https://api.github.com/repos/") + kGitHubOwnerRepo + "/commits/main";
        std::string body;
        if (!HttpsGetToString(apiUrl, body, err)) {
            return false;
        }

        size_t objStart = SkipWs(body, 0);
        if (objStart >= body.size() || body[objStart] != '{') {
            err = "Invalid GitHub commit response";
            return false;
        }
        size_t objEnd = FindMatchingEnd(body, objStart, '{', '}');
        if (objEnd == std::string::npos) {
            err = "Malformed GitHub commit JSON";
            return false;
        }

        std::string sha;
        GetObjString(body, objStart, objEnd, "sha", sha);
        if (sha.size() > 7) sha.resize(7);
        if (sha.empty()) sha = "latest";

        std::string dateStr;
        size_t commitVal = 0;
        if (FindTopLevelField(body, objStart, objEnd, "commit", commitVal) &&
            commitVal < objEnd && body[commitVal] == '{') {
            size_t cEnd = FindMatchingEnd(body, commitVal, '{', '}');
            size_t committerVal = 0;
            if (cEnd != std::string::npos &&
                FindTopLevelField(body, commitVal, cEnd, "committer", committerVal) &&
                committerVal < cEnd && body[committerVal] == '{') {
                size_t cmEnd = FindMatchingEnd(body, committerVal, '{', '}');
                if (cmEnd != std::string::npos) {
                    GetObjString(body, committerVal, cmEnd, "date", dateStr);
                }
            }
        }
        if (dateStr.size() > 10) dateStr.resize(10);

        outRel = ReleaseInfo();
        outRel.tagName = "main-" + sha;
        outRel.name = "main (" + sha + (dateStr.empty() ? "" : ", " + dateStr) + ")";
        outRel.publishedAt = dateStr;
        outRel.isMainFallback = true;

        ReleaseAsset pluginAsset;
        const char *dir = VariantDirName(cfg.variantId);
        pluginAsset.name = std::string("default_") + dir + ".3gx";
        pluginAsset.downloadUrl = std::string("https://raw.githubusercontent.com/") +
                                  kGitHubOwnerRepo + "/main/" + dir + "/default.3gx";
        pluginAsset.size = 0;
        pluginAsset.updatedAt = dateStr;
        outRel.assets.push_back(pluginAsset);
        return true;
    }

    static std::string ResolvePluginInstallPath(void)
    {
        u64 tid = Process::GetTitleID();
        if (tid != 0) {
            char tidPath[96];
            std::snprintf(tidPath, sizeof(tidPath), "%s/%016llX/default.3gx",
                          kPluginsDir, (unsigned long long)tid);
            if (FileExists(tidPath)) {
                return std::string(tidPath);
            }
        }
        return std::string(kPluginsDir) + "/default.3gx";
    }

    static bool Validate3gxHeader(const char *path, std::string &err)
    {
        uint64_t sz = 0;
        if (!FileExists(path, &sz) || sz <= 64) {
            err = "Downloaded .3gx is empty or too small";
            return false;
        }
        File f;
        if (File::Open(f, path, File::READ) != File::SUCCESS) {
            err = "Cannot open downloaded .3gx for verification";
            return false;
        }
        char magic[8] = {0};
        int r = f.Read(magic, 8);
        f.Close();
        if (r != File::SUCCESS || std::memcmp(magic, "3GX$0002", 8) != 0) {
            err = "Invalid .3gx header (not 3GX$0002)";
            return false;
        }
        return true;
    }

    enum ResourceStatus {
        RES_NEW = 0,
        RES_UPDATE = 1,
        RES_UP_TO_DATE = 2
    };

    static ResourceStatus CheckResourceStatus(const ReleaseAsset &asset, const std::string &relTag,
                                            const std::map<std::string, std::string> &state)
    {
        std::string localPath = std::string(kOfflineDir) + "/" + asset.name;
        uint64_t localSize = 0;
        if (!FileExists(localPath.c_str(), &localSize)) {
            return RES_NEW;
        }
        std::map<std::string, std::string>::const_iterator itSize = state.find("asset." + asset.name + ".size");
        std::map<std::string, std::string>::const_iterator itUpd = state.find("asset." + asset.name + ".updated_at");
        std::map<std::string, std::string>::const_iterator itTag = state.find("asset." + asset.name + ".tag");

        if (asset.size > 0 && localSize != asset.size) {
            return RES_UPDATE;
        }
        if (itUpd != state.end() && !asset.updatedAt.empty() && itUpd->second != asset.updatedAt) {
            return RES_UPDATE;
        }
        if (itTag != state.end() && !relTag.empty() && itTag->second != relTag) {
            if (itUpd == state.end() || asset.updatedAt.empty()) {
                return RES_UPDATE;
            }
        }
        if (itSize == state.end() && itTag == state.end()) {
            // File exists on SD from manual copy; only mark Update if size differs
            return (asset.size > 0 && localSize != asset.size) ? RES_UPDATE : RES_UP_TO_DATE;
        }
        return RES_UP_TO_DATE;
    }

    static bool HandleOfflineResourceUpdates(const Config &cfg, const ReleaseInfo &rel,
                                           std::map<std::string, std::string> &state,
                                           std::string &summaryOut, bool &anyUpdated,
                                           const std::map<std::string, std::string> *preFetchedHashes = nullptr,
                                           bool preFetchedManifestFound = false)
    {
        std::vector<const ReleaseAsset *> resources = CollectResourceAssets(rel);
        bool hasOfflineDir = DirExists(kOfflineDir);
        if (resources.empty()) {
            return true;
        }
        if (!cfg.isOfflinePlugin && !hasOfflineDir) {
            // Still offer if the release includes hosted dictionary/resource assets
        }

        std::vector<ResourceStatus> statuses(resources.size(), RES_UP_TO_DATE);
        int outdatedCount = 0;
        uint64_t outdatedBytes = 0;
        for (size_t i = 0; i < resources.size(); ++i) {
            statuses[i] = CheckResourceStatus(*resources[i], rel.tagName, state);
            if (statuses[i] != RES_UP_TO_DATE) {
                ++outdatedCount;
                outdatedBytes += resources[i]->size;
            }
        }

        std::vector<std::string> opts;
        int optAll = -1;
        int optSelect = -1;
        if (outdatedCount > 0) {
            optAll = (int)opts.size();
            opts.push_back("Update all outdated (" + std::to_string(outdatedCount) +
                           ", " + FormatBytes(outdatedBytes) + ")");
        }
        optSelect = (int)opts.size();
        opts.push_back("Select resources to update...");
        int optSkip = (int)opts.size();
        opts.push_back("Skip resource updates");

        std::string header = "Offline Dictionaries & Resources\nRelease: " + rel.tagName + "\n";
        if (outdatedCount > 0) {
            header += std::to_string(outdatedCount) + " new/updated resource(s) available.";
        } else {
            header += "All " + std::to_string(resources.size()) + " hosted resource(s) appear up to date.";
        }

        Keyboard kbd(header, opts);
        int choice = kbd.Open();
        if (choice < 0 || choice == optSkip) {
            return true;
        }

        std::vector<size_t> toDownload;
        if (choice == optAll) {
            for (size_t i = 0; i < resources.size(); ++i) {
                if (statuses[i] != RES_UP_TO_DATE) toDownload.push_back(i);
            }
        } else if (choice == optSelect) {
            std::vector<bool> picked(resources.size(), false);
            while (!OCR_ShouldAbortUpdater()) {
                std::vector<std::string> itemOpts;
                for (size_t i = 0; i < resources.size(); ++i) {
                    const char *tag = (statuses[i] == RES_NEW) ? "New" :
                                      (statuses[i] == RES_UPDATE) ? "Update" : "OK";
                    std::string mark = picked[i] ? "[x] " : "[ ] ";
                    itemOpts.push_back(mark + resources[i]->name + " [" + tag + ", " +
                                       FormatBytes(resources[i]->size) + "]");
                }
                int idxDone = (int)itemOpts.size();
                itemOpts.push_back("Download selected");
                int idxCancel = (int)itemOpts.size();
                itemOpts.push_back("Cancel");

                Keyboard selKbd("Select Offline Resources (" + rel.tagName + ")", itemOpts);
                int c = selKbd.Open();
                if (c < 0 || c == idxCancel) return true;
                if (c == idxDone) break;
                if (c >= 0 && (size_t)c < resources.size()) {
                    picked[(size_t)c] = !picked[(size_t)c];
                }
            }
            for (size_t i = 0; i < resources.size(); ++i) {
                if (picked[i]) toDownload.push_back(i);
            }
        }

        if (toDownload.empty()) return true;

        if (cfg.releaseOfflineAssets) {
            cfg.releaseOfflineAssets();
        }
        EnsureDirExists(kOfflineDir);

        int okCount = 0;
        std::map<std::string, std::string> releaseHashes;
        bool manifestFound = false;
        if (preFetchedHashes) {
            releaseHashes = *preFetchedHashes;
            manifestFound = preFetchedManifestFound;
        } else {
            std::string sumErr;
            if (!FetchReleaseChecksums(rel, releaseHashes, manifestFound, sumErr)) {
                MessageBox("Verification Failed", sumErr, DialogType::DialogOk)();
                return false;
            }
        }

        for (size_t k = 0; k < toDownload.size(); ++k) {
            const ReleaseAsset *a = resources[toDownload[k]];
            std::string destPath = std::string(kOfflineDir) + "/" + a->name;
            std::string tmpPath  = destPath + ".tmp";
            std::string dlErr;
            std::string actualHex;
            if (!HttpsDownloadToFile(a->downloadUrl, tmpPath, a->size, a->name, actualHex, dlErr)) {
                MessageBox("Resource Download Failed",
                           "Failed to download " + a->name + ":\n" + dlErr,
                           DialogType::DialogOk)();
                break;
            }
            if (!VerifyAssetChecksum(a->name, actualHex, releaseHashes, manifestFound, dlErr)) {
                File::Remove(tmpPath);
                MessageBox("Verification Failed", dlErr, DialogType::DialogOk)();
                break;
            }
            if (!AtomicReplaceFile(tmpPath.c_str(), destPath.c_str(), dlErr)) {
                MessageBox("Resource Install Failed", dlErr, DialogType::DialogOk)();
                break;
            }
            state["asset." + a->name + ".tag"] = rel.tagName;
            state["asset." + a->name + ".updated_at"] = a->updatedAt;
            state["asset." + a->name + ".size"] = std::to_string(a->size);
            SaveUpdateState(state);
            ++okCount;
            anyUpdated = true;
            summaryOut += "- " + a->name + " (" + FormatBytes(a->size) + ")\n";
        }
        return okCount > 0;
    }

} // anonymous namespace

    void CheckForUpdatesInteractive(const Config &cfg)
    {
        if (OCR_ShouldAbortUpdater()) return;

        std::string netDiag;
        DrawStatusScreen("Check for Updates", "Initializing Wi-Fi / network...", "", -1, false);
        if (!OCR_EnsureNetworkReady(netDiag)) {
            MessageBox("Network Error",
                       "Could not initialize Wi-Fi for update check.\n\n" + netDiag,
                       DialogType::DialogOk)();
            return;
        }

        DrawStatusScreen("Check for Updates", "Checking GitHub for updates...",
                         kGitHubOwnerRepo, -1, true);

        std::string relUrl = std::string("https://api.github.com/repos/") + kGitHubOwnerRepo + "/releases?per_page=10";
        std::string relJson;
        std::string err;
        if (!HttpsGetToString(relUrl, relJson, err)) {
            MessageBox("Update Check Failed",
                       "Could not query GitHub Releases:\n" + err,
                       DialogType::DialogOk)();
            return;
        }

        std::vector<ReleaseInfo> releases = ParseReleasesJson(relJson);
        if (releases.empty()) {
            MessageBox("Update Check Failed",
                       "No published GitHub Releases were found for " + std::string(kGitHubOwnerRepo) + ".",
                       DialogType::DialogOk)();
            return;
        }

        std::map<std::string, std::string> state = LoadUpdateState();
        std::string installedTag = state["plugin_tag"];

        struct VariantChoice {
            const char *id;
            const char *label;
        };
        static const VariantChoice kVariants[] = {
            {"full", "Full (PC Server)"},
            {"slim", "Slim (O3DS Mode 3)"},
            {"homebrew", "Homebrew (PC Server)"},
            {"n3ds_offline", "N3DS Offline (Standalone)"},
            {"o3ds_offline", "O3DS Offline (Standalone)"},
        };

        std::string targetVariantId = cfg.variantId ? cfg.variantId : "full";
        std::string targetVariantLabel = cfg.variantLabel ? cfg.variantLabel : targetVariantId;
        for (size_t vi = 0; vi < sizeof(kVariants) / sizeof(kVariants[0]); ++vi) {
            if (targetVariantId == kVariants[vi].id) {
                targetVariantLabel = kVariants[vi].label;
                break;
            }
        }

        int sel = -1;
        int optResourcesOnly = -1;
        int optSwitchBuild = -1;
        int optCancel = -1;
        std::vector<int> optToRelIdx;

        while (true) {
            std::vector<std::string> menuOpts;
            optToRelIdx.clear();
            optResourcesOnly = -1;
            optSwitchBuild = -1;
            optCancel = -1;

            for (size_t i = 0; i < releases.size(); ++i) {
                const ReleaseAsset *pa = FindPluginAssetForVariant(releases[i], targetVariantId.c_str());
                if (!pa) continue;
                std::string label = releases[i].tagName;
                if (releases[i].isMainFallback && !releases[i].name.empty()) {
                    label = releases[i].name;
                } else if (!releases[i].name.empty() && releases[i].name != releases[i].tagName) {
                    label += " (" + releases[i].name + ")";
                }
                if (i == 0) label += " [Latest]";
                if (!installedTag.empty() && installedTag == releases[i].tagName &&
                    (!cfg.variantId || targetVariantId == cfg.variantId)) {
                    label += " [Installed]";
                }
                if (pa->size > 0) label += " (" + FormatBytes(pa->size) + ")";
                menuOpts.push_back(label);
                optToRelIdx.push_back((int)i);
            }

            std::vector<const ReleaseAsset *> latestResources = CollectResourceAssets(releases[0]);
            if (!latestResources.empty()) {
                optResourcesOnly = (int)menuOpts.size();
                menuOpts.push_back("Check offline resources only (" + releases[0].tagName + ")");
            }

            optSwitchBuild = (int)menuOpts.size();
            menuOpts.push_back("Switch plugin build (" + targetVariantLabel + ")...");

            optCancel = (int)menuOpts.size();
            menuOpts.push_back("Cancel");

            std::string kbdTitle = std::string(cfg.variantLabel) + " v" + cfg.currentVersion;
            if (!installedTag.empty()) kbdTitle += " (Installed: " + installedTag + ")";
            if (cfg.variantId && targetVariantId != cfg.variantId) {
                kbdTitle += "\nTarget build: " + targetVariantLabel;
            } else {
                kbdTitle += "\nSelect a version to download:";
            }

            Keyboard relKbd(kbdTitle, menuOpts);
            sel = relKbd.Open();
            if (sel < 0 || sel == optCancel) {
                return;
            }
            if (sel == optSwitchBuild) {
                std::vector<std::string> varOpts;
                std::vector<size_t> varIdx;
                for (size_t vi = 0; vi < sizeof(kVariants) / sizeof(kVariants[0]); ++vi) {
                    bool foundInAny = false;
                    for (size_t ri = 0; ri < releases.size(); ++ri) {
                        if (FindPluginAssetForVariant(releases[ri], kVariants[vi].id) != nullptr) {
                            foundInAny = true;
                            break;
                        }
                    }
                    if (!foundInAny) continue;
                    std::string vLabel = kVariants[vi].label;
                    if (cfg.variantId && std::strcmp(kVariants[vi].id, cfg.variantId) == 0) {
                        vLabel += " [Current]";
                    }
                    if (targetVariantId == kVariants[vi].id) {
                        vLabel += " *";
                    }
                    varOpts.push_back(vLabel);
                    varIdx.push_back(vi);
                }
                int vCancel = (int)varOpts.size();
                varOpts.push_back("Back");
                Keyboard varKbd("Select plugin build to install:", varOpts);
                int vsel = varKbd.Open();
                if (vsel >= 0 && vsel < vCancel) {
                    size_t chosenVi = varIdx[(size_t)vsel];
                    targetVariantId = kVariants[chosenVi].id;
                    targetVariantLabel = kVariants[chosenVi].label;
                }
                continue;
            }
            if (optToRelIdx.empty() && sel != optResourcesOnly) {
                MessageBox("No Updates Found",
                           "No matching ." + std::string("3gx") + " build for variant '" +
                           targetVariantId + "' was found on GitHub.",
                           DialogType::DialogOk)();
                continue;
            }
            break;
        }

        bool anyUpdated = false;
        std::string summary;

        if (sel == optResourcesOnly) {
            HandleOfflineResourceUpdates(cfg, releases[0], state, summary, anyUpdated);
        } else {
            const ReleaseInfo &chosen = releases[(size_t)optToRelIdx[(size_t)sel]];
            const ReleaseAsset *pluginAsset = FindPluginAssetForVariant(chosen, targetVariantId.c_str());
            if (!pluginAsset) {
                MessageBox("Error", "Selected release has no matching .3gx asset.", DialogType::DialogOk)();
                return;
            }

            std::string destPath = ResolvePluginInstallPath();
            std::string tmpPath  = destPath + ".tmp";
            EnsureDirExists(kPluginsDir);
            size_t lastSlash = destPath.rfind('/');
            if (lastSlash != std::string::npos) {
                EnsureDirExists(destPath.substr(0, lastSlash).c_str());
            }

            std::map<std::string, std::string> releaseHashes;
            bool manifestFound = false;
            std::string dlErr;
            if (!FetchReleaseChecksums(chosen, releaseHashes, manifestFound, dlErr)) {
                MessageBox("Verification Failed", dlErr, DialogType::DialogOk)();
                return;
            }

            std::string actualHex;
            if (!HttpsDownloadToFile(pluginAsset->downloadUrl, tmpPath, pluginAsset->size,
                                     pluginAsset->name, actualHex, dlErr)) {
                MessageBox("Download Failed",
                           "Failed to download plugin:\n" + dlErr,
                           DialogType::DialogOk)();
                return;
            }

            if (!VerifyAssetChecksum(pluginAsset->name, actualHex, releaseHashes, manifestFound, dlErr)) {
                File::Remove(tmpPath);
                MessageBox("Verification Failed", dlErr, DialogType::DialogOk)();
                return;
            }

            if (!Validate3gxHeader(tmpPath.c_str(), dlErr)) {
                File::Remove(tmpPath);
                MessageBox("Verification Failed", dlErr, DialogType::DialogOk)();
                return;
            }

            if (!AtomicReplaceFile(tmpPath.c_str(), destPath.c_str(), dlErr)) {
                MessageBox("Install Failed", dlErr, DialogType::DialogOk)();
                return;
            }

            state["plugin_tag"] = chosen.tagName;
            state["plugin_variant"] = targetVariantId;
            SaveUpdateState(state);
            anyUpdated = true;
            summary += "- Plugin (" + targetVariantLabel + "): " + chosen.tagName + " -> " + destPath + "\n";

            // Also check offline dictionaries / hosted resources in this release
            if (cfg.isOfflinePlugin || targetVariantId == "n3ds_offline" || targetVariantId == "o3ds_offline") {
                DrawStatusScreen("Checking Updates", "Checking offline resources...", "", -1, false);
                HandleOfflineResourceUpdates(cfg, chosen, state, summary, anyUpdated,
                                             &releaseHashes, manifestFound);
            }
        }

        if (anyUpdated) {
            MessageBox("Update Complete",
                       "Installed updates:\n" + summary +
                       "\nPlease restart the game for changes to take effect.",
                       DialogType::DialogOk)();
        } else {
            OSD::Notify("No updates were installed.");
        }
    }

} // namespace PluginUpdater
