#include <3ds.h>
#include <arpa/inet.h>
#include <malloc.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha256.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "github_ca_bundle.hpp"

extern "C" {
    u32 __ctru_heap_size = 0x01000000;        // 16 MiB app heap
    u32 __ctru_linear_heap_size = 0x00400000; // 4 MiB linear heap (instead of 32 MiB default)
}

namespace {

static const char *kRepoApiUrl      = "https://api.github.com/repos/mchurcher92/3ds-ocr/releases";
static const char *kUserAgent       = "3ds-ocr-installer/1.0";
static const char *kUpdateStatePath = "/luma/ocr_update_state.txt";
static const char *kLumaConfigPath  = "/luma/config.ini";

static PrintConsole s_topCon;
static PrintConsole s_botCon;
static bool s_isNew3DS = false;
static u32 *s_socBuf = nullptr;
static std::deque<std::pair<std::string, std::string>> s_logLines;

// -----------------------------------------------------------------------------
// Console UI Helpers
// -----------------------------------------------------------------------------

static void RenderLogRegion()
{
    consoleSelect(&s_topCon);
    for (int i = 0; i < 21; ++i) {
        printf("\x1b[%d;1H\x1b[K", 3 + i);
        if (i < (int)s_logLines.size()) {
            std::string txt = s_logLines[i].second;
            if (txt.size() > 49) txt.resize(49);
            printf("%s%s\x1b[0m", s_logLines[i].first.c_str(), txt.c_str());
        }
    }
}

static void LogLine(const char *colorCode, const std::string &msg)
{
    s_logLines.push_back({colorCode ? colorCode : "", msg});
    while (s_logLines.size() > 21) s_logLines.pop_front();
    RenderLogRegion();
    gfxFlushBuffers();
    gfxSwapBuffers();
}

static void DrawProgressLine(const std::string &label, u64 doneBytes, u64 totalBytes,
                             double speedKBs, int streams, const char *cipher)
{
    consoleSelect(&s_topCon);
    int pct = (totalBytes > 0) ? (int)((doneBytes * 100ULL) / totalBytes) : 0;
    if (pct > 100) pct = 100;
    int bars = (pct * 20) / 100;
    char bar[24];
    for (int i = 0; i < 20; ++i) bar[i] = (i < bars) ? '#' : '-';
    bar[20] = '\0';

    double doneMb = (double)doneBytes / (1024.0 * 1024.0);
    double totMb  = (double)totalBytes / (1024.0 * 1024.0);

    // Print on row 26..28 (bottom of top screen)
    printf("\x1b[26;1H\x1b[K\x1b[36m%s\x1b[0m", label.c_str());
    printf("\x1b[27;1H\x1b[K[%s] %3d%%  %.2f/%.2f MB", bar, pct, doneMb, totMb);
    printf("\x1b[28;1H\x1b[K%.0f KB/s  (%dx %s)", speedKBs, streams, cipher ? cipher : "TLS");
    gfxFlushBuffers();
    gfxSwapBuffers();
}

static void ClearProgressLines()
{
    consoleSelect(&s_topCon);
    printf("\x1b[26;1H\x1b[K\x1b[27;1H\x1b[K\x1b[28;1H\x1b[K");
    gfxFlushBuffers();
    gfxSwapBuffers();
}

// -----------------------------------------------------------------------------
// Filesystem & SHA-256 Helpers
// -----------------------------------------------------------------------------

static bool EnsureDir(const char *path)
{
    FS_Archive sdmc = 0;
    if (R_FAILED(FSUSER_OpenArchive(&sdmc, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        return false;
    }
    Result r = FSUSER_CreateDirectory(sdmc, fsMakePath(PATH_ASCII, path), 0);
    FSUSER_CloseArchive(sdmc);
    return R_SUCCEEDED(r) || r == (Result)0xC82044BE; // already exists
}

static bool FileExists(const char *path)
{
    FILE *fp = std::fopen(path, "rb");
    if (!fp) return false;
    std::fclose(fp);
    return true;
}

static bool AtomicReplaceFile(const char *tmpPath, const char *destPath, std::string &err)
{
    std::string bakPath = std::string(destPath) + ".bak";
    bool hadExisting = FileExists(destPath);
    if (hadExisting) {
        std::remove(bakPath.c_str());
        if (std::rename(destPath, bakPath.c_str()) != 0) {
            err = "Failed to backup existing file";
            std::remove(tmpPath);
            return false;
        }
    }
    if (std::rename(tmpPath, destPath) == 0) {
        if (hadExisting) std::remove(bakPath.c_str());
        return true;
    }
    if (hadExisting) std::rename(bakPath.c_str(), destPath);
    std::remove(tmpPath);
    err = "Failed to move file into place";
    return false;
}

static std::string Sha256ToHex(const uint8_t digest[32])
{
    static const char *kHex = "0123456789abcdef";
    std::string s(64, '0');
    for (int i = 0; i < 32; ++i) {
        s[i * 2]     = kHex[(digest[i] >> 4) & 0xF];
        s[i * 2 + 1] = kHex[digest[i] & 0xF];
    }
    return s;
}

static bool ComputeFileSha256(const char *path, std::string &outHex)
{
    FILE *fp = std::fopen(path, "rb");
    if (!fp) return false;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts_ret(&ctx, 0);
    std::vector<uint8_t> buf(32768);
    while (true) {
        size_t n = std::fread(buf.data(), 1, buf.size(), fp);
        if (n > 0) mbedtls_sha256_update_ret(&ctx, buf.data(), n);
        if (n < buf.size()) break;
    }
    std::fclose(fp);
    uint8_t digest[32];
    mbedtls_sha256_finish_ret(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    outHex = Sha256ToHex(digest);
    return true;
}

// -----------------------------------------------------------------------------
// Luma3DS Config & Update State
// -----------------------------------------------------------------------------

enum class LoaderStatus { MissingConfig, Disabled, Enabled };

static LoaderStatus CheckLumaPluginLoader()
{
    FILE *fp = std::fopen(kLumaConfigPath, "rb");
    if (!fp) return LoaderStatus::MissingConfig;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 65536) {
        std::fclose(fp);
        return LoaderStatus::Disabled;
    }
    std::string content((size_t)sz, '\0');
    std::fread(&content[0], 1, (size_t)sz, fp);
    std::fclose(fp);

    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        std::string line = (nl == std::string::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? content.size() : nl + 1;
        // Trim whitespace
        std::string clean;
        for (char c : line) {
            if (c != ' ' && c != '\t' && c != '\r') clean.push_back(c);
        }
        if (clean == "enable_plugin_loader=1") return LoaderStatus::Enabled;
        if (clean == "enable_plugin_loader=0") return LoaderStatus::Disabled;
    }
    return LoaderStatus::Disabled;
}

static bool EnableLumaPluginLoader(std::string &outMsg)
{
    EnsureDir("/luma");
    std::string content;
    FILE *fp = std::fopen(kLumaConfigPath, "rb");
    if (fp) {
        std::fseek(fp, 0, SEEK_END);
        long sz = std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        if (sz > 0 && sz < 65536) {
            content.resize((size_t)sz);
            std::fread(&content[0], 1, (size_t)sz, fp);
        }
        std::fclose(fp);
    }

    std::string out;
    bool found = false;
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        std::string line = (nl == std::string::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? content.size() : nl + 1;
        std::string clean;
        for (char c : line) {
            if (c != ' ' && c != '\t' && c != '\r') clean.push_back(c);
        }
        if (clean.rfind("enable_plugin_loader=", 0) == 0) {
            out += "enable_plugin_loader = 1\n";
            found = true;
        } else {
            while (!line.empty() && line.back() == '\r') line.pop_back();
            out += line + "\n";
        }
    }
    if (!found) {
        out += "enable_plugin_loader = 1\n";
    }

    std::string tmp = std::string(kLumaConfigPath) + ".tmp";
    FILE *wfp = std::fopen(tmp.c_str(), "wb");
    if (!wfp) {
        outMsg = "Failed to open /luma/config.ini.tmp";
        return false;
    }
    std::fwrite(out.data(), 1, out.size(), wfp);
    std::fclose(wfp);
    if (!AtomicReplaceFile(tmp.c_str(), kLumaConfigPath, outMsg)) return false;
    outMsg = "Enabled plugin loader in /luma/config.ini";
    return true;
}

static std::map<std::string, std::string> LoadUpdateState()
{
    std::map<std::string, std::string> st;
    FILE *fp = std::fopen(kUpdateStatePath, "rb");
    if (!fp) return st;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 65536) {
        std::fclose(fp);
        return st;
    }
    std::string buf((size_t)sz, '\0');
    std::fread(&buf[0], 1, (size_t)sz, fp);
    std::fclose(fp);
    size_t pos = 0;
    while (pos < buf.size()) {
        size_t nl = buf.find('\n', pos);
        std::string line = (nl == std::string::npos) ? buf.substr(pos) : buf.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? buf.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq != std::string::npos) st[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return st;
}

static void SaveUpdateState(const std::map<std::string, std::string> &st)
{
    EnsureDir("/luma");
    std::string out;
    for (const auto &kv : st) out += kv.first + "=" + kv.second + "\n";
    std::string tmp = std::string(kUpdateStatePath) + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return;
    std::fwrite(out.data(), 1, out.size(), fp);
    std::fclose(fp);
    std::string err;
    AtomicReplaceFile(tmp.c_str(), kUpdateStatePath, err);
}

// -----------------------------------------------------------------------------
// HTTPS / TLS Client
// -----------------------------------------------------------------------------

static mbedtls_x509_crt s_caCert;
static mbedtls_entropy_context s_entropy;
static mbedtls_ctr_drbg_context s_ctrDrbg;
static LightLock s_drbgLock;
static bool s_tlsGlobalInited = false;

static int LockedDrbgRandom(void *p_rng, unsigned char *output, size_t output_len)
{
    LightLock_Lock(&s_drbgLock);
    int r = mbedtls_ctr_drbg_random(p_rng, output, output_len);
    LightLock_Unlock(&s_drbgLock);
    return r;
}

static bool InitTlsGlobals(std::string &err)
{
    if (s_tlsGlobalInited) return true;
    LightLock_Init(&s_drbgLock);
    mbedtls_x509_crt_init(&s_caCert);
    mbedtls_entropy_init(&s_entropy);
    mbedtls_ctr_drbg_init(&s_ctrDrbg);

    char pers[64];
    std::snprintf(pers, sizeof(pers), "3ds_ocr_inst_%llu", (unsigned long long)svcGetSystemTick());
    int r = mbedtls_ctr_drbg_seed(&s_ctrDrbg, mbedtls_entropy_func, &s_entropy,
                                  (const unsigned char *)pers, std::strlen(pers));
    if (r != 0) {
        err = "DRBG seed failed";
        return false;
    }
    r = mbedtls_x509_crt_parse(&s_caCert, (const unsigned char *)kGitHubCaBundlePem,
                               std::strlen(kGitHubCaBundlePem) + 1);
    if (r < 0) {
        err = "CA bundle parse failed";
        return false;
    }
    s_tlsGlobalInited = true;
    return true;
}

static bool ParseUrl(const std::string &url, std::string &host, std::string &port, std::string &path)
{
    if (url.rfind("https://", 0) != 0) return false;
    size_t hostStart = 8;
    size_t slash = url.find('/', hostStart);
    std::string hostPort = (slash == std::string::npos) ? url.substr(hostStart) : url.substr(hostStart, slash - hostStart);
    path = (slash == std::string::npos) ? "/" : url.substr(slash);
    size_t colon = hostPort.find(':');
    if (colon != std::string::npos) {
        host = hostPort.substr(0, colon);
        port = hostPort.substr(colon + 1);
    } else {
        host = hostPort;
        port = "443";
    }
    return !host.empty();
}

struct TlsConn {
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    bool open{false};
    std::string cipherName;

    TlsConn() {
        mbedtls_net_init(&net);
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
    }
    ~TlsConn() { Close(); }

    void Close() {
        if (open) {
            mbedtls_ssl_close_notify(&ssl);
            open = false;
        }
        mbedtls_net_free(&net);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
    }

    bool Connect(const std::string &host, const std::string &port, std::string &err) {
        Close();
        mbedtls_net_init(&net);
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);

        int r = mbedtls_net_connect(&net, host.c_str(), port.c_str(), MBEDTLS_NET_PROTO_TCP);
        if (r != 0) {
            err = "TCP connect failed (" + std::to_string(r) + ")";
            return false;
        }
        int rcvBuf = 131072;
        setsockopt(net.fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

        if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                        MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
            err = "SSL config failed";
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
#ifdef MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256
            MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256,
#endif
#ifdef MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256
            MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
#endif
            0
        };
        if (kFastCiphers[0] != 0) {
            mbedtls_ssl_conf_ciphersuites(&conf, kFastCiphers);
        }
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&conf, &s_caCert, nullptr);
        mbedtls_ssl_conf_rng(&conf, LockedDrbgRandom, &s_ctrDrbg);
        mbedtls_ssl_conf_read_timeout(&conf, 20000);

        if (mbedtls_ssl_setup(&ssl, &conf) != 0 ||
            mbedtls_ssl_set_hostname(&ssl, host.c_str()) != 0) {
            err = "SSL setup failed";
            return false;
        }
        mbedtls_ssl_set_bio(&ssl, &net, mbedtls_net_send, mbedtls_net_recv, mbedtls_net_recv_timeout);

        while ((r = mbedtls_ssl_handshake(&ssl)) != 0) {
            if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
                err = "TLS handshake failed (" + std::to_string(r) + ")";
                return false;
            }
        }
        const char *cs = mbedtls_ssl_get_ciphersuite(&ssl);
        if (cs && std::strstr(cs, "CHACHA20")) cipherName = "ChaCha20";
        else if (cs && std::strstr(cs, "GCM")) cipherName = "AES-GCM";
        else cipherName = "TLS";
        open = true;
        return true;
    }

    bool WriteAll(const char *data, size_t len) {
        size_t sent = 0;
        while (sent < len) {
            int r = mbedtls_ssl_write(&ssl, (const unsigned char *)data + sent, len - sent);
            if (r > 0) sent += (size_t)r;
            else if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) return false;
        }
        return true;
    }
};

struct HttpResponseHeader {
    int statusCode{0};
    long long contentLength{-1};
    long long totalRangeSize{-1};
    bool chunked{false};
    std::string location;
};

static std::string ToLowerStr(std::string s)
{
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static bool ReadHttpHeaderAndInitialBody(TlsConn &conn, HttpResponseHeader &hdr, std::string &initialBody)
{
    std::string raw;
    char buf[2048];
    size_t hdrEnd = std::string::npos;
    while (raw.size() < 32768) {
        int r = mbedtls_ssl_read(&conn.ssl, (unsigned char *)buf, sizeof(buf));
        if (r > 0) {
            raw.append(buf, (size_t)r);
            hdrEnd = raw.find("\r\n\r\n");
            if (hdrEnd != std::string::npos) break;
        } else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        } else {
            return false;
        }
    }
    if (hdrEnd == std::string::npos) return false;

    std::string hStr = raw.substr(0, hdrEnd);
    initialBody = raw.substr(hdrEnd + 4);

    size_t pos = 0;
    bool firstLine = true;
    while (pos < hStr.size()) {
        size_t nl = hStr.find("\r\n", pos);
        std::string line = (nl == std::string::npos) ? hStr.substr(pos) : hStr.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? hStr.size() : nl + 2;
        if (firstLine) {
            firstLine = false;
            size_t sp = line.find(' ');
            if (sp != std::string::npos) hdr.statusCode = std::atoi(line.c_str() + sp + 1);
            continue;
        }
        size_t col = line.find(':');
        if (col == std::string::npos) continue;
        std::string k = ToLowerStr(line.substr(0, col));
        std::string v = line.substr(col + 1);
        size_t vs = v.find_first_not_of(" \t");
        if (vs != std::string::npos) v = v.substr(vs);
        if (k == "content-length") hdr.contentLength = std::atoll(v.c_str());
        else if (k == "location") hdr.location = v;
        else if (k == "transfer-encoding" && ToLowerStr(v).find("chunked") != std::string::npos) hdr.chunked = true;
        else if (k == "content-range") {
            size_t sl = v.find('/');
            if (sl != std::string::npos) hdr.totalRangeSize = std::atoll(v.c_str() + sl + 1);
        }
    }
    return true;
}

static bool DecodeChunked(const std::string &in, std::string &out)
{
    out.clear();
    size_t pos = 0;
    while (pos < in.size()) {
        size_t nl = in.find("\r\n", pos);
        if (nl == std::string::npos) break;
        std::string szHex = in.substr(pos, nl - pos);
        size_t semi = szHex.find(';');
        if (semi != std::string::npos) szHex = szHex.substr(0, semi);
        unsigned long chunkLen = std::strtoul(szHex.c_str(), nullptr, 16);
        pos = nl + 2;
        if (chunkLen == 0) return true;
        if (pos + chunkLen > in.size()) return false;
        out.append(in.data() + pos, chunkLen);
        pos += chunkLen + 2;
    }
    return true;
}

static bool HttpGetToMemory(const std::string &url, std::string &outBody, std::string &err,
                            const char *extraHeader = nullptr)
{
    std::string curUrl = url;
    for (int redir = 0; redir < 6; ++redir) {
        std::string host, port, path;
        if (!ParseUrl(curUrl, host, port, path)) {
            err = "Invalid HTTPS URL";
            return false;
        }
        TlsConn conn;
        if (!conn.Connect(host, port, err)) return false;

        std::string req = "GET " + path + " HTTP/1.1\r\n"
                          "Host: " + host + "\r\n"
                          "User-Agent: " + std::string(kUserAgent) + "\r\n"
                          "Accept: application/vnd.github+json, */*\r\n"
                          "Connection: close\r\n";
        if (extraHeader && *extraHeader) {
            req += extraHeader;
            req += "\r\n";
        }
        req += "\r\n";
        if (!conn.WriteAll(req.data(), req.size())) {
            err = "HTTP write failed";
            return false;
        }

        HttpResponseHeader hdr;
        std::string body;
        if (!ReadHttpHeaderAndInitialBody(conn, hdr, body)) {
            err = "HTTP header read failed";
            return false;
        }
        if ((hdr.statusCode == 301 || hdr.statusCode == 302 || hdr.statusCode == 303 ||
             hdr.statusCode == 307 || hdr.statusCode == 308) && !hdr.location.empty()) {
            curUrl = hdr.location;
            continue;
        }
        if (hdr.statusCode < 200 || hdr.statusCode >= 300) {
            err = "HTTP " + std::to_string(hdr.statusCode);
            return false;
        }

        char buf[16384];
        while (hdr.contentLength < 0 || (long long)body.size() < hdr.contentLength) {
            int r = mbedtls_ssl_read(&conn.ssl, (unsigned char *)buf, sizeof(buf));
            if (r > 0) body.append(buf, (size_t)r);
            else if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) break;
            else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            else break;
        }
        if (hdr.chunked) {
            if (!DecodeChunked(body, outBody)) {
                err = "Chunked decode failed";
                return false;
            }
        } else {
            outBody = std::move(body);
        }
        return true;
    }
    err = "Too many redirects";
    return false;
}

static bool ResolveFinalUrlAndSize(const std::string &url, std::string &finalUrl,
                                   u64 &totalSize, bool &supportsRange, std::string &err)
{
    std::string curUrl = url;
    supportsRange = false;
    totalSize = 0;
    for (int redir = 0; redir < 6; ++redir) {
        std::string host, port, path;
        if (!ParseUrl(curUrl, host, port, path)) {
            err = "Invalid URL";
            return false;
        }
        TlsConn conn;
        if (!conn.Connect(host, port, err)) return false;

        std::string req = "GET " + path + " HTTP/1.1\r\n"
                          "Host: " + host + "\r\n"
                          "User-Agent: " + std::string(kUserAgent) + "\r\n"
                          "Range: bytes=0-0\r\n"
                          "Connection: close\r\n\r\n";
        if (!conn.WriteAll(req.data(), req.size())) {
            err = "Probe write failed";
            return false;
        }
        HttpResponseHeader hdr;
        std::string body;
        if (!ReadHttpHeaderAndInitialBody(conn, hdr, body)) {
            err = "Probe read failed";
            return false;
        }
        if ((hdr.statusCode == 301 || hdr.statusCode == 302 || hdr.statusCode == 303 ||
             hdr.statusCode == 307 || hdr.statusCode == 308) && !hdr.location.empty()) {
            curUrl = hdr.location;
            continue;
        }
        finalUrl = curUrl;
        if (hdr.statusCode == 206 && hdr.totalRangeSize > 0) {
            supportsRange = true;
            totalSize = (u64)hdr.totalRangeSize;
            return true;
        }
        if (hdr.statusCode == 200 && hdr.contentLength > 0) {
            supportsRange = false;
            totalSize = (u64)hdr.contentLength;
            return true;
        }
        err = "Probe HTTP " + std::to_string(hdr.statusCode);
        return false;
    }
    err = "Too many redirects";
    return false;
}

// -----------------------------------------------------------------------------
// Parallel Range Downloader -> File + SHA256
// -----------------------------------------------------------------------------

struct RingSlot {
    u8 *buf{nullptr};
    size_t cap{0};
    size_t len{0};
    u64 chunkIdx{0};
    bool ready{false};
    bool inUse{false};
};

struct WorkerCtx {
    int id{0};
    std::string url;
    u64 totalSize{0};
    size_t chunkSize{0};
    u64 totalChunks{0};
    int numStreams{0};

    std::atomic<u64> *nextChunk{nullptr};
    std::atomic<u64> *bytesDone{nullptr};
    std::atomic<bool> *failed{nullptr};
    std::atomic<bool> *cancel{nullptr};

    u64 *nextWriteIdx{nullptr};
    RingSlot *slots{nullptr};
    LightLock *ringLock{nullptr};
    LightEvent *slotFreed{nullptr};
    LightEvent *slotReady{nullptr};

    char cipher[16]{0};
    std::string err;
    Thread thread{nullptr};
};

static bool DownloadRangeIntoBuffer(const std::string &url, u64 startByte, u64 endByte,
                                    u8 *dst, size_t expectedLen,
                                    std::atomic<u64> *bytesDone, std::atomic<bool> *cancel,
                                    size_t &outBytesAdded,
                                    char *outCipher, size_t outCipherLen, std::string &err)
{
    outBytesAdded = 0;
    std::string curUrl = url;
    for (int redir = 0; redir < 4; ++redir) {
        std::string host, port, path;
        if (!ParseUrl(curUrl, host, port, path)) {
            err = "Bad range URL";
            return false;
        }
        TlsConn conn;
        if (!conn.Connect(host, port, err)) return false;
        if (outCipher && outCipherLen > 0) {
            std::snprintf(outCipher, outCipherLen, "%s", conn.cipherName.c_str());
        }

        char rangeHdr[64];
        std::snprintf(rangeHdr, sizeof(rangeHdr), "Range: bytes=%llu-%llu\r\n",
                      (unsigned long long)startByte, (unsigned long long)endByte);
        std::string req = "GET " + path + " HTTP/1.1\r\n"
                          "Host: " + host + "\r\n"
                          "User-Agent: " + std::string(kUserAgent) + "\r\n" +
                          std::string(rangeHdr) +
                          "Connection: close\r\n\r\n";
        if (!conn.WriteAll(req.data(), req.size())) {
            err = "Range write failed";
            return false;
        }

        HttpResponseHeader hdr;
        std::string body;
        if (!ReadHttpHeaderAndInitialBody(conn, hdr, body)) {
            err = "Range header failed";
            return false;
        }
        if ((hdr.statusCode == 301 || hdr.statusCode == 302 || hdr.statusCode == 303 ||
             hdr.statusCode == 307 || hdr.statusCode == 308) && !hdr.location.empty()) {
            curUrl = hdr.location;
            continue;
        }
        if (hdr.statusCode != 206 && hdr.statusCode != 200) {
            err = "Range HTTP " + std::to_string(hdr.statusCode);
            return false;
        }

        size_t got = 0;
        if (!body.empty()) {
            size_t take = std::min(body.size(), expectedLen);
            std::memcpy(dst, body.data(), take);
            got += take;
            outBytesAdded += take;
            if (bytesDone) bytesDone->fetch_add(take, std::memory_order_relaxed);
        }
        while (got < expectedLen) {
            if (cancel && cancel->load(std::memory_order_acquire)) {
                err = "Cancelled";
                return false;
            }
            size_t want = std::min<size_t>(16384, expectedLen - got);
            int r = mbedtls_ssl_read(&conn.ssl, dst + got, want);
            if (r > 0) {
                got += (size_t)r;
                outBytesAdded += (size_t)r;
                if (bytesDone) bytesDone->fetch_add((u64)r, std::memory_order_relaxed);
            } else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                continue;
            } else {
                err = "Range stream truncated";
                return false;
            }
        }
        return true;
    }
    err = "Range redirect loop";
    return false;
}

static void RangeWorkerMain(void *arg)
{
    WorkerCtx *w = (WorkerCtx *)arg;
    for (;;) {
        if (w->failed->load(std::memory_order_acquire) || w->cancel->load(std::memory_order_acquire)) break;
        u64 cIdx = w->nextChunk->fetch_add(1, std::memory_order_relaxed);
        if (cIdx >= w->totalChunks) break;

        u64 startB = cIdx * (u64)w->chunkSize;
        u64 endB = std::min<u64>(w->totalSize, startB + (u64)w->chunkSize) - 1;
        size_t expect = (size_t)(endB - startB + 1);
        int slotIdx = (int)(cIdx % (u64)w->numStreams);

        // Wait until slot is free AND this chunk is within the active ring window
        for (;;) {
            if (w->failed->load(std::memory_order_acquire) || w->cancel->load(std::memory_order_acquire)) return;
            LightLock_Lock(w->ringLock);
            bool canClaim = !w->slots[slotIdx].inUse && !w->slots[slotIdx].ready &&
                            cIdx < (*w->nextWriteIdx + (u64)w->numStreams);
            if (canClaim) {
                w->slots[slotIdx].inUse = true;
            }
            LightLock_Unlock(w->ringLock);
            if (canClaim) break;
            LightEvent_WaitTimeout(w->slotFreed, 20000000ULL);
        }

        bool ok = false;
        std::string lastErr;
        for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
            if (w->failed->load(std::memory_order_acquire) || w->cancel->load(std::memory_order_acquire)) return;
            size_t added = 0;
            ok = DownloadRangeIntoBuffer(w->url, startB, endB,
                                         w->slots[slotIdx].buf, expect,
                                         w->bytesDone, w->cancel, added,
                                         w->cipher, sizeof(w->cipher), lastErr);
            if (!ok) {
                if (added > 0) w->bytesDone->fetch_sub((u64)added, std::memory_order_relaxed);
                svcSleepThread(200000000ULL);
            }
        }
        if (!ok) {
            LightLock_Lock(w->ringLock);
            w->slots[slotIdx].inUse = false;
            LightLock_Unlock(w->ringLock);
            w->err = lastErr;
            w->failed->store(true, std::memory_order_release);
            LightEvent_Signal(w->slotReady);
            return;
        }

        LightLock_Lock(w->ringLock);
        w->slots[slotIdx].len = expect;
        w->slots[slotIdx].chunkIdx = cIdx;
        w->slots[slotIdx].ready = true;
        LightLock_Unlock(w->ringLock);
        LightEvent_Signal(w->slotReady);
    }
}

static bool DownloadAndVerifyFile(const std::string &url, const std::string &label,
                                  const char *destPath, const std::string &expectedSha256,
                                  std::string &err)
{
    std::string finalUrl;
    u64 totalSize = 0;
    bool supportsRange = false;
    if (!ResolveFinalUrlAndSize(url, finalUrl, totalSize, supportsRange, err)) {
        return false;
    }

    std::string tmpPath = std::string(destPath) + ".tmp";
    FILE *outFp = std::fopen(tmpPath.c_str(), "wb");
    if (!outFp) {
        err = "Failed to create " + tmpPath;
        return false;
    }

    mbedtls_sha256_context shaCtx;
    mbedtls_sha256_init(&shaCtx);
    mbedtls_sha256_starts_ret(&shaCtx, 0);

    bool ok = true;
    u64 tStart = svcGetSystemTick();

    if (!supportsRange || totalSize < 524288ULL) {
        // Single-stream download
        std::string host, port, path;
        if (!ParseUrl(finalUrl, host, port, path)) {
            err = "Bad URL";
            ok = false;
        } else {
            TlsConn conn;
            if (!conn.Connect(host, port, err)) {
                ok = false;
            } else {
                std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host +
                                  "\r\nUser-Agent: " + std::string(kUserAgent) +
                                  "\r\nConnection: close\r\n\r\n";
                if (!conn.WriteAll(req.data(), req.size())) {
                    err = "Write failed";
                    ok = false;
                } else {
                    HttpResponseHeader hdr;
                    std::string body;
                    if (!ReadHttpHeaderAndInitialBody(conn, hdr, body) || hdr.statusCode != 200) {
                        err = "HTTP " + std::to_string(hdr.statusCode);
                        ok = false;
                    } else {
                        u64 written = 0;
                        if (!body.empty()) {
                            std::fwrite(body.data(), 1, body.size(), outFp);
                            mbedtls_sha256_update_ret(&shaCtx, (const unsigned char *)body.data(), body.size());
                            written += body.size();
                        }
                        std::vector<u8> rbuf(16384);
                        while (written < totalSize) {
                            int r = mbedtls_ssl_read(&conn.ssl, rbuf.data(), rbuf.size());
                            if (r > 0) {
                                std::fwrite(rbuf.data(), 1, (size_t)r, outFp);
                                mbedtls_sha256_update_ret(&shaCtx, rbuf.data(), (size_t)r);
                                written += (u64)r;
                                double sec = (double)(svcGetSystemTick() - tStart) / 268123000.0;
                                double kbs = (sec > 0.05) ? ((double)written / 1024.0 / sec) : 0.0;
                                DrawProgressLine(label, written, totalSize, kbs, 1, conn.cipherName.c_str());
                            } else if (r == 0 || r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                                break;
                            } else if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
                                continue;
                            } else {
                                err = "Read interrupted";
                                ok = false;
                                break;
                            }
                        }
                        if (ok && written != totalSize) {
                            err = "Incomplete download";
                            ok = false;
                        }
                    }
                }
            }
        }
    } else {
        // Multi-stream ring-buffer parallel download
        int numStreams = s_isNew3DS ? 6 : 3;
        size_t chunkSize = s_isNew3DS ? (1024u * 1024u) : (512u * 1024u);

        std::vector<RingSlot> slots((size_t)numStreams);
        bool allocOk = true;
        for (int i = 0; i < numStreams; ++i) {
            slots[i].buf = (u8 *)memalign(0x1000, chunkSize);
            if (!slots[i].buf) { allocOk = false; break; }
            slots[i].cap = chunkSize;
        }
        if (!allocOk && s_isNew3DS) {
            for (auto &sl : slots) { std::free(sl.buf); sl.buf = nullptr; }
            chunkSize = 512u * 1024u;
            allocOk = true;
            for (int i = 0; i < numStreams; ++i) {
                slots[i].buf = (u8 *)memalign(0x1000, chunkSize);
                if (!slots[i].buf) { allocOk = false; break; }
                slots[i].cap = chunkSize;
            }
        }
        if (!allocOk) {
            for (auto &sl : slots) std::free(sl.buf);
            std::fclose(outFp);
            std::remove(tmpPath.c_str());
            mbedtls_sha256_free(&shaCtx);
            err = "Out of memory for download ring";
            return false;
        }

        u64 totalChunks = (totalSize + chunkSize - 1) / chunkSize;
        std::atomic<u64> nextChunk{0};
        std::atomic<u64> bytesDone{0};
        std::atomic<bool> failed{false};
        std::atomic<bool> cancel{false};
        LightLock ringLock;
        LightEvent slotFreed;
        LightEvent slotReady;
        LightLock_Init(&ringLock);
        LightEvent_Init(&slotFreed, RESET_ONESHOT);
        LightEvent_Init(&slotReady, RESET_ONESHOT);

        u64 nextWriteIdx = 0;
        std::vector<WorkerCtx> workers((size_t)numStreams);
        for (int i = 0; i < numStreams; ++i) {
            workers[i].id = i;
            workers[i].url = finalUrl;
            workers[i].totalSize = totalSize;
            workers[i].chunkSize = chunkSize;
            workers[i].totalChunks = totalChunks;
            workers[i].numStreams = numStreams;
            workers[i].nextChunk = &nextChunk;
            workers[i].bytesDone = &bytesDone;
            workers[i].failed = &failed;
            workers[i].cancel = &cancel;
            workers[i].nextWriteIdx = &nextWriteIdx;
            workers[i].slots = slots.data();
            workers[i].ringLock = &ringLock;
            workers[i].slotFreed = &slotFreed;
            workers[i].slotReady = &slotReady;
            int core = s_isNew3DS ? ((i % 2 == 0) ? 2 : 3) : 0;
            workers[i].thread = threadCreate(RangeWorkerMain, &workers[i], 32768, 0x32, core, false);
            if (!workers[i].thread) {
                failed.store(true, std::memory_order_release);
            }
        }

        u64 lastUiTick = 0;
        u64 winStartTick = tStart;
        u64 winStartBytes = 0;
        double smoothKBs = 0.0;

        while (!failed.load(std::memory_order_acquire) && !cancel.load(std::memory_order_acquire)) {
            hidScanInput();
            if (hidKeysDown() & KEY_B) {
                cancel.store(true, std::memory_order_release);
                err = "Cancelled";
                break;
            }
            u64 curWriteIdx = 0;
            bool haveChunk = false;
            size_t writeLen = 0;
            LightLock_Lock(&ringLock);
            curWriteIdx = nextWriteIdx;
            if (curWriteIdx >= totalChunks) {
                LightLock_Unlock(&ringLock);
                break;
            }
            int slotIdx = (int)(curWriteIdx % (u64)numStreams);
            if (slots[slotIdx].ready && slots[slotIdx].chunkIdx == curWriteIdx) {
                haveChunk = true;
                writeLen = slots[slotIdx].len;
            }
            LightLock_Unlock(&ringLock);

            if (haveChunk) {
                if (std::fwrite(slots[slotIdx].buf, 1, writeLen, outFp) != writeLen) {
                    err = "SD write failed";
                    failed.store(true, std::memory_order_release);
                    break;
                }
                mbedtls_sha256_update_ret(&shaCtx, slots[slotIdx].buf, writeLen);
                LightLock_Lock(&ringLock);
                slots[slotIdx].ready = false;
                slots[slotIdx].inUse = false;
                ++nextWriteIdx;
                LightLock_Unlock(&ringLock);
                LightEvent_Signal(&slotFreed);
            } else {
                u64 now = svcGetSystemTick();
                if ((now - lastUiTick) > 26812300ULL * 2ULL) { // ~200ms
                    lastUiTick = now;
                    u64 curB = bytesDone.load(std::memory_order_relaxed);
                    double winSec = (double)(now - winStartTick) / 268123000.0;
                    if (winSec >= 1.5) {
                        smoothKBs = (double)(curB - winStartBytes) / 1024.0 / winSec;
                        winStartTick = now;
                        winStartBytes = curB;
                    } else {
                        double totSec = (double)(now - tStart) / 268123000.0;
                        smoothKBs = (totSec > 0.1) ? ((double)curB / 1024.0 / totSec) : 0.0;
                    }
                    const char *cName = workers[0].cipher[0] ? workers[0].cipher : "TLS";
                    DrawProgressLine(label, curB, totalSize, smoothKBs, numStreams, cName);
                }
                LightEvent_WaitTimeout(&slotReady, 50000000ULL);
            }
        }

        if (failed.load(std::memory_order_acquire) || cancel.load(std::memory_order_acquire)) {
            ok = false;
            cancel.store(true, std::memory_order_release);
            LightEvent_Signal(&slotFreed);
            for (auto &w : workers) {
                if (!w.err.empty() && err.empty()) err = w.err;
            }
            if (err.empty()) err = "Download failed";
        }
        for (auto &w : workers) {
            if (w.thread) {
                threadJoin(w.thread, U64_MAX);
                threadFree(w.thread);
            }
        }
        for (auto &sl : slots) std::free(sl.buf);
    }

    std::fclose(outFp);
    ClearProgressLines();

    uint8_t digest[32];
    mbedtls_sha256_finish_ret(&shaCtx, digest);
    mbedtls_sha256_free(&shaCtx);

    if (!ok) {
        std::remove(tmpPath.c_str());
        return false;
    }

    std::string actualSha = Sha256ToHex(digest);
    if (actualSha != expectedSha256) {
        std::remove(tmpPath.c_str());
        err = "SHA-256 mismatch for " + label;
        return false;
    }
    return AtomicReplaceFile(tmpPath.c_str(), destPath, err);
}

// -----------------------------------------------------------------------------
// GitHub Release Parser
// -----------------------------------------------------------------------------

struct ReleaseInfo {
    std::string tag;
    std::map<std::string, std::string> assetUrls; // name -> browser_download_url
    std::map<std::string, std::string> sha256s;   // name -> hex
};

static std::string ExtractJsonStrField(const std::string &obj, size_t startPos, const char *key, size_t *outEnd = nullptr)
{
    std::string pat = std::string("\"") + key + "\":";
    size_t p = obj.find(pat, startPos);
    if (p == std::string::npos) return "";
    p += pat.size();
    while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t')) ++p;
    if (p >= obj.size() || obj[p] != '"') return "";
    ++p;
    std::string val;
    while (p < obj.size() && obj[p] != '"') {
        if (obj[p] == '\\' && p + 1 < obj.size()) {
            ++p;
            if (obj[p] == 'n') val.push_back('\n');
            else val.push_back(obj[p]);
        } else {
            val.push_back(obj[p]);
        }
        ++p;
    }
    if (outEnd) *outEnd = (p < obj.size()) ? (p + 1) : p;
    return val;
}

static bool FetchLatestRelease(ReleaseInfo &out, std::string &err)
{
    out = ReleaseInfo();
    std::string json;
    if (!HttpGetToMemory(kRepoApiUrl, json, err)) return false;

    // Pick first release object with assets
    size_t tagPos = json.find("\"tag_name\":");
    if (tagPos == std::string::npos) {
        err = "No GitHub releases found";
        return false;
    }
    out.tag = ExtractJsonStrField(json, tagPos, "tag_name");
    size_t assetsPos = json.find("\"assets\":", tagPos);
    size_t nextRelPos = json.find("\"tag_name\":", tagPos + 10);
    if (assetsPos == std::string::npos || (nextRelPos != std::string::npos && assetsPos > nextRelPos)) {
        err = "Release has no assets";
        return false;
    }

    size_t scan = assetsPos;
    while (true) {
        size_t urlPos = json.find("\"browser_download_url\":", scan);
        if (urlPos == std::string::npos || (nextRelPos != std::string::npos && urlPos > nextRelPos)) break;
        size_t endPos = urlPos;
        std::string url = ExtractJsonStrField(json, urlPos, "browser_download_url", &endPos);
        if (!url.empty()) {
            size_t sl = url.find_last_of('/');
            std::string name = (sl == std::string::npos) ? url : url.substr(sl + 1);
            out.assetUrls[name] = url;
        }
        scan = endPos;
    }

    auto itSha = out.assetUrls.find("SHA256SUMS.txt");
    if (itSha == out.assetUrls.end()) {
        err = "Release missing SHA256SUMS.txt";
        return false;
    }

    std::string sumsBody;
    if (!HttpGetToMemory(itSha->second, sumsBody, err)) {
        err = "SHA256SUMS fetch failed: " + err;
        return false;
    }
    size_t pos = 0;
    while (pos < sumsBody.size()) {
        size_t nl = sumsBody.find('\n', pos);
        std::string line = (nl == std::string::npos) ? sumsBody.substr(pos) : sumsBody.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? sumsBody.size() : nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() < 67) continue;
        std::string hash = ToLowerStr(line.substr(0, 64));
        size_t sp = line.find_first_not_of(" \t*", 64);
        if (sp == std::string::npos) continue;
        std::string fname = line.substr(sp);
        out.sha256s[fname] = hash;
    }
    return !out.sha256s.empty();
}

// -----------------------------------------------------------------------------
// Install Flows
// -----------------------------------------------------------------------------

struct InstallItem {
    const char *assetName;
    const char *destPath;
};

static bool RunInstallPack(const ReleaseInfo &rel, const char *variant,
                           const InstallItem *items, size_t count)
{
    EnsureDir("/luma");
    EnsureDir("/luma/plugins");
    EnsureDir("/luma/ocr_offline");

    std::map<std::string, std::string> st = LoadUpdateState();
    for (size_t i = 0; i < count; ++i) {
        const auto &it = items[i];
        auto urlIt = rel.assetUrls.find(it.assetName);
        auto shaIt = rel.sha256s.find(it.assetName);
        if (urlIt == rel.assetUrls.end() || shaIt == rel.sha256s.end()) {
            LogLine("\x1b[31m", std::string("[ERR] Missing asset: ") + it.assetName);
            return false;
        }
        std::string existingSha;
        if (ComputeFileSha256(it.destPath, existingSha) && existingSha == shaIt->second) {
            LogLine("\x1b[32m", std::string("[OK] ") + it.assetName + " (up to date)");
            st[std::string("sha.") + it.assetName] = shaIt->second;
            continue;
        }

        LogLine("\x1b[36m", std::string("[DL] ") + it.assetName + "...");
        std::string err;
        if (!DownloadAndVerifyFile(urlIt->second, it.assetName, it.destPath, shaIt->second, err)) {
            LogLine("\x1b[31m", std::string("[ERR] ") + err);
            return false;
        }
        st[std::string("sha.") + it.assetName] = shaIt->second;
        LogLine("\x1b[32m", std::string("[OK] Installed ") + it.assetName);
    }

    st["tag"] = rel.tag;
    st["variant"] = variant;
    SaveUpdateState(st);

    if (CheckLumaPluginLoader() != LoaderStatus::Enabled) {
        std::string lMsg;
        if (EnableLumaPluginLoader(lMsg)) {
            LogLine("\x1b[32m", "[OK] " + lMsg);
            LogLine("\x1b[33m", "NOTE: Reboot 3DS once for Luma Plugin Loader.");
        } else {
            LogLine("\x1b[33m", "Enable Plugin Loader in Rosalina (L+Down+Select).");
        }
    }
    LogLine("\x1b[32m", "Install complete! Launch a game to use 3DS OCR.");
    return true;
}

static void DrawBottomMenu(int cursor, const ReleaseInfo &rel, bool hasRel, LoaderStatus lumaSt)
{
    consoleSelect(&s_botCon);
    consoleClear();
    printf("\x1b[36m=== 3DS OCR Installer ===\x1b[0m\n");
    printf("Console : %s\n", s_isNew3DS ? "New 3DS (Offline Ready)" : "Old 3DS (Slim Only)");
    printf("Release : %s\n", hasRel ? rel.tag.c_str() : "Not loaded");
    printf("Luma3DS : %s\n\n",
           lumaSt == LoaderStatus::Enabled ? "\x1b[32mPlugin Loader ON\x1b[0m"
           : (lumaSt == LoaderStatus::Disabled ? "\x1b[33mPlugin Loader OFF\x1b[0m"
                                               : "\x1b[33mNo config.ini\x1b[0m"));

    const char *labels[8] = {
        "Install/Update Universal (2MiB Auto)",
        "Update Universal (Plugin+Payload)",
        "Install/Update N3DS Offline (Full)",
        "Update N3DS Offline (Plugin+Payload)",
        "Install/Update Slim (Online Only)",
        "Enable Luma3DS Plugin Loader",
        "Refresh Release Info",
        "Exit"
    };
    for (int i = 0; i < 8; ++i) {
        printf("%s %s\n", (i == cursor) ? "\x1b[33m>\x1b[0m" : " ", labels[i]);
    }
    printf("\n\x1b[90m[D-Pad] Move  [A] Select  [START] Exit\x1b[0m\n");
    gfxFlushBuffers();
    gfxSwapBuffers();
}

} // namespace

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    gfxInitDefault();
    consoleInit(GFX_TOP, &s_topCon);
    consoleInit(GFX_BOTTOM, &s_botCon);
    osSetSpeedupEnable(true);

    bool n3ds = false;
    APT_CheckNew3DS(&n3ds);
    s_isNew3DS = n3ds;

    consoleSelect(&s_topCon);
    printf("\x1b[36m3DS Japanese OCR Installer\x1b[0m\n");
    printf("----------------------------------------\n");

    acInit();
    s_socBuf = (u32 *)memalign(0x1000, 0x100000);
    bool socOk = (s_socBuf && R_SUCCEEDED(socInit(s_socBuf, 0x100000)));
    std::string tlsErr;
    bool tlsOk = InitTlsGlobals(tlsErr);

    ReleaseInfo rel;
    bool hasRel = false;
    if (!socOk) {
        LogLine("\x1b[31m", "[ERR] socInit failed");
    } else if (!tlsOk) {
        LogLine("\x1b[31m", "[ERR] " + tlsErr);
    } else {
        LogLine("\x1b[36m", "Checking GitHub for latest release...");
        std::string rErr;
        hasRel = FetchLatestRelease(rel, rErr);
        if (hasRel) {
            LogLine("\x1b[32m", "Found release: " + rel.tag);
        } else {
            LogLine("\x1b[31m", "Release check failed: " + rErr);
        }
    }

    int cursor = 0;
    LoaderStatus lumaSt = CheckLumaPluginLoader();
    DrawBottomMenu(cursor, rel, hasRel, lumaSt);

    static const InstallItem kUniversalFullItems[] = {
        {"default_universal.3gx",        "/luma/plugins/default.3gx"},
        {"ocr_payload_universal.bin",    "/luma/ocr_offline/ocr_payload.bin"},
        {"ocr_ppocrv4_int8.bin",         "/luma/ocr_offline/ocr_ppocrv4_int8.bin"},
        {"ocr_det_int8.bin",             "/luma/ocr_offline/ocr_det_int8.bin"},
        {"font_pack.bin",                "/luma/ocr_offline/font_pack.bin"},
        {"jmdict_offline.bin",           "/luma/ocr_offline/jmdict_offline.bin"},
        {"kanjidic_offline.bin",         "/luma/ocr_offline/kanjidic_offline.bin"},
    };
    static const InstallItem kUniversalPluginOnlyItems[] = {
        {"default_universal.3gx",        "/luma/plugins/default.3gx"},
        {"ocr_payload_universal.bin",    "/luma/ocr_offline/ocr_payload.bin"},
    };
    static const InstallItem kFullOfflineItems[] = {
        {"default_n3ds_offline.3gx",     "/luma/plugins/default.3gx"},
        {"ocr_payload_n3ds_offline.bin", "/luma/ocr_offline/ocr_payload.bin"},
        {"ocr_ppocrv4_int8.bin",         "/luma/ocr_offline/ocr_ppocrv4_int8.bin"},
        {"ocr_det_int8.bin",             "/luma/ocr_offline/ocr_det_int8.bin"},
        {"font_pack.bin",                "/luma/ocr_offline/font_pack.bin"},
        {"jmdict_offline.bin",           "/luma/ocr_offline/jmdict_offline.bin"},
        {"kanjidic_offline.bin",         "/luma/ocr_offline/kanjidic_offline.bin"},
    };
    static const InstallItem kPluginOnlyItems[] = {
        {"default_n3ds_offline.3gx",     "/luma/plugins/default.3gx"},
        {"ocr_payload_n3ds_offline.bin", "/luma/ocr_offline/ocr_payload.bin"},
    };
    static const InstallItem kSlimItems[] = {
        {"default_slim.3gx", "/luma/plugins/default.3gx"},
    };

    while (aptMainLoop()) {
        hidScanInput();
        u32 kDown = hidKeysDown();
        if (kDown & KEY_START) break;

        if (kDown & KEY_DOWN) {
            cursor = (cursor + 1) % 8;
            DrawBottomMenu(cursor, rel, hasRel, lumaSt);
        } else if (kDown & KEY_UP) {
            cursor = (cursor + 7) % 8;
            DrawBottomMenu(cursor, rel, hasRel, lumaSt);
        } else if (kDown & KEY_A) {
            if (cursor == 7) break;
            if (cursor == 6) {
                LogLine("\x1b[36m", "Refreshing release info...");
                std::string rErr;
                hasRel = FetchLatestRelease(rel, rErr);
                LogLine(hasRel ? "\x1b[32m" : "\x1b[31m", hasRel ? ("Found: " + rel.tag) : rErr);
            } else if (cursor == 5) {
                std::string lMsg;
                bool ok = EnableLumaPluginLoader(lMsg);
                LogLine(ok ? "\x1b[32m" : "\x1b[31m", lMsg);
                lumaSt = CheckLumaPluginLoader();
            } else if (!hasRel) {
                LogLine("\x1b[31m", "No release loaded; refresh first.");
            } else if (cursor == 0) {
                RunInstallPack(rel, "universal", kUniversalFullItems,
                               sizeof(kUniversalFullItems) / sizeof(kUniversalFullItems[0]));
                lumaSt = CheckLumaPluginLoader();
            } else if (cursor == 1) {
                RunInstallPack(rel, "universal", kUniversalPluginOnlyItems,
                               sizeof(kUniversalPluginOnlyItems) / sizeof(kUniversalPluginOnlyItems[0]));
                lumaSt = CheckLumaPluginLoader();
            } else if (cursor == 2) {
                RunInstallPack(rel, "n3ds_offline", kFullOfflineItems,
                               sizeof(kFullOfflineItems) / sizeof(kFullOfflineItems[0]));
                lumaSt = CheckLumaPluginLoader();
            } else if (cursor == 3) {
                RunInstallPack(rel, "n3ds_offline", kPluginOnlyItems,
                               sizeof(kPluginOnlyItems) / sizeof(kPluginOnlyItems[0]));
                lumaSt = CheckLumaPluginLoader();
            } else if (cursor == 4) {
                RunInstallPack(rel, "slim", kSlimItems,
                               sizeof(kSlimItems) / sizeof(kSlimItems[0]));
                lumaSt = CheckLumaPluginLoader();
            }
            DrawBottomMenu(cursor, rel, hasRel, lumaSt);
        }
        gspWaitForVBlank();
    }

    if (s_tlsGlobalInited) {
        mbedtls_x509_crt_free(&s_caCert);
        mbedtls_ctr_drbg_free(&s_ctrDrbg);
        mbedtls_entropy_free(&s_entropy);
    }
    if (socOk) socExit();
    std::free(s_socBuf);
    acExit();
    gfxExit();
    return 0;
}
