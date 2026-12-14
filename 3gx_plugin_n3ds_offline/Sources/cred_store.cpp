#include "cred_store.hpp"

#include <3ds.h>
#include <3ds/services/sslc.h>
#include <CTRPluginFramework.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include <mbedtls/chachapoly.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

using namespace CTRPluginFramework;

namespace CredStore
{
namespace
{
    static const char    *kPinCfgPath        = "/luma/ocr_cred_pin.cfg";
    static const uint8_t  kMagic[4]          = { 'O', 'C', 'R', '1' };
    static const uint8_t  kFormatVersion     = 1;
    static const uint8_t  kFlagPinEnabled    = 0x01;
    static const size_t   kSaltSize          = 16;
    static const size_t   kNonceSize         = 12;
    static const size_t   kTagSize           = 16;
    static const size_t   kAadHeaderSize     = 4 + 1 + 1 + 2 + kSaltSize + kNonceSize; // 36
    static const size_t   kTotalHeaderSize   = kAadHeaderSize + kTagSize;            // 52
    static const uint32_t kPbkdf2Iterations  = 25000;
    static const char    *kAnkiPath          = "/luma/ocr_anki.txt";
    static const char    *kPskPath           = "/luma/ocr_psk.txt";

    struct PinConfig {
        bool loaded;
        bool pinEnabled;
        bool pinPrompted;
    };

    static PinConfig s_pinCfg = { false, false, false };
    static std::string s_sessionPin;

    static void WipeString(std::string &s)
    {
        if (!s.empty()) {
            mbedtls_platform_zeroize(&s[0], s.size());
        }
        s.clear();
    }

    static bool GenerateRandom(uint8_t *out, size_t len)
    {
        bool ok = false;
        if (R_SUCCEEDED(psInit())) {
            if (R_SUCCEEDED(PS_GenerateRandomBytes(out, len))) {
                ok = true;
            }
            psExit();
        }
        if (!ok && R_SUCCEEDED(sslcInit(0))) {
            if (R_SUCCEEDED(sslcGenerateRandomData(out, len))) {
                ok = true;
            }
            sslcExit();
        }
        return ok;
    }

    static void LoadPinConfig(void)
    {
        if (s_pinCfg.loaded) return;
        s_pinCfg.loaded = true;
        s_pinCfg.pinEnabled = false;
        s_pinCfg.pinPrompted = false;

        File f;
        if (File::Open(f, kPinCfgPath, File::READ) != File::SUCCESS) {
            return;
        }
        u64 sz = f.GetSize();
        if (sz > 0 && sz <= 1024) {
            std::string buf((size_t)sz, '\0');
            if (f.Read(&buf[0], (u32)sz) == File::SUCCESS) {
                size_t pos = 0;
                while (pos < buf.size()) {
                    size_t nl = buf.find('\n', pos);
                    std::string line = (nl == std::string::npos) ? buf.substr(pos) : buf.substr(pos, nl - pos);
                    pos = (nl == std::string::npos) ? buf.size() : nl + 1;
                    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
                        line.pop_back();
                    }
                    if (line == "pin_enabled=1") s_pinCfg.pinEnabled = true;
                    else if (line == "pin_enabled=0") s_pinCfg.pinEnabled = false;
                    else if (line == "pin_prompted=1") s_pinCfg.pinPrompted = true;
                    else if (line == "pin_prompted=0") s_pinCfg.pinPrompted = false;
                }
            }
        }
        f.Close();
    }

    static bool SavePinConfig(void)
    {
        LoadPinConfig();
        std::string out = std::string("pin_enabled=") + (s_pinCfg.pinEnabled ? "1" : "0") + "\n"
                        + "pin_prompted=" + (s_pinCfg.pinPrompted ? "1" : "0") + "\n";
        std::string tmp = std::string(kPinCfgPath) + ".tmp";
        File f;
        if (File::Open(f, tmp, File::WRITE | File::CREATE | File::TRUNCATE) != File::SUCCESS) {
            return false;
        }
        bool ok = (f.Write(out.data(), (u32)out.size()) == File::SUCCESS);
        f.Flush();
        f.Close();
        if (!ok) {
            File::Remove(tmp);
            return false;
        }
        if (File::Exists(kPinCfgPath) == 1) {
            File::Remove(kPinCfgPath);
        }
        if (File::Rename(tmp, kPinCfgPath) != File::SUCCESS) {
            File::Remove(tmp);
            return false;
        }
        return true;
    }

    static void DeriveHwSecret(const char *domain, uint8_t out32[32])
    {
        u64 lfcs = 0;
        u32 devId = 0;
        uint8_t hwInput[32];
        uint8_t hwOut[32];
        std::memset(hwInput, 0, sizeof(hwInput));
        std::memset(hwOut, 0, sizeof(hwOut));

        bool psReady = R_SUCCEEDED(psInit());
        if (psReady) {
            PS_GetLocalFriendCodeSeed(&lfcs);
            PS_GetDeviceId(&devId);
        }

        mbedtls_sha256_context sha;
        mbedtls_sha256_init(&sha);
        mbedtls_sha256_starts_ret(&sha, 0);
        static const char kHwTag[] = "3ds-ocr-hw-key-v1";
        mbedtls_sha256_update_ret(&sha, (const unsigned char *)kHwTag, sizeof(kHwTag) - 1);
        mbedtls_sha256_update_ret(&sha, (const unsigned char *)&lfcs, sizeof(lfcs));
        mbedtls_sha256_update_ret(&sha, (const unsigned char *)&devId, sizeof(devId));
        if (domain) {
            mbedtls_sha256_update_ret(&sha, (const unsigned char *)domain, std::strlen(domain));
        }
        mbedtls_sha256_finish_ret(&sha, hwInput);
        mbedtls_sha256_free(&sha);

        bool aesOk = false;
        if (psReady) {
            uint8_t iv[16];
            std::memset(iv, 0, sizeof(iv));
            if (R_SUCCEEDED(PS_EncryptDecryptAes(sizeof(hwInput), hwInput, hwOut,
                                                 PS_ALGORITHM_CBC_ENC, PS_KEYSLOT_0D, iv))) {
                aesOk = true;
            }
            mbedtls_platform_zeroize(iv, sizeof(iv));
            psExit();
        }
        if (!aesOk) {
            std::memcpy(hwOut, hwInput, sizeof(hwOut));
        }

        mbedtls_sha256_init(&sha);
        mbedtls_sha256_starts_ret(&sha, 0);
        mbedtls_sha256_update_ret(&sha, hwOut, sizeof(hwOut));
        mbedtls_sha256_update_ret(&sha, (const unsigned char *)&lfcs, sizeof(lfcs));
        mbedtls_sha256_update_ret(&sha, (const unsigned char *)&devId, sizeof(devId));
        if (domain) {
            mbedtls_sha256_update_ret(&sha, (const unsigned char *)domain, std::strlen(domain));
        }
        mbedtls_sha256_finish_ret(&sha, out32);
        mbedtls_sha256_free(&sha);

        mbedtls_platform_zeroize(&lfcs, sizeof(lfcs));
        mbedtls_platform_zeroize(&devId, sizeof(devId));
        mbedtls_platform_zeroize(hwInput, sizeof(hwInput));
        mbedtls_platform_zeroize(hwOut, sizeof(hwOut));
    }

    static bool DeriveFileKey(const char *domain, const uint8_t salt[kSaltSize],
                              bool usePin, const std::string &pin, uint8_t outKey[32])
    {
        uint8_t hwSecret[32];
        DeriveHwSecret(domain, hwSecret);

        const mbedtls_md_info_t *mdInfo = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
        if (!mdInfo) {
            mbedtls_platform_zeroize(hwSecret, sizeof(hwSecret));
            return false;
        }

        bool ok = false;
        if (!usePin) {
            mbedtls_md_context_t ctx;
            mbedtls_md_init(&ctx);
            if (mbedtls_md_setup(&ctx, mdInfo, 1) == 0 &&
                mbedtls_md_hmac_starts(&ctx, hwSecret, sizeof(hwSecret)) == 0) {
                static const char kTag[] = "3ds-ocr-cred-v1";
                mbedtls_md_hmac_update(&ctx, (const unsigned char *)kTag, sizeof(kTag) - 1);
                if (domain) {
                    mbedtls_md_hmac_update(&ctx, (const unsigned char *)domain, std::strlen(domain));
                }
                mbedtls_md_hmac_update(&ctx, salt, kSaltSize);
                if (mbedtls_md_hmac_finish(&ctx, outKey) == 0) {
                    ok = true;
                }
            }
            mbedtls_md_free(&ctx);
        } else {
            uint8_t saltAndHw[kSaltSize + 32];
            std::memcpy(saltAndHw, salt, kSaltSize);
            std::memcpy(saltAndHw + kSaltSize, hwSecret, 32);

            mbedtls_md_context_t ctx;
            mbedtls_md_init(&ctx);
            if (mbedtls_md_setup(&ctx, mdInfo, 1) == 0 &&
                mbedtls_pkcs5_pbkdf2_hmac(&ctx,
                                          (const unsigned char *)pin.data(), pin.size(),
                                          saltAndHw, sizeof(saltAndHw),
                                          kPbkdf2Iterations, 32, outKey) == 0) {
                ok = true;
            }
            mbedtls_md_free(&ctx);
            mbedtls_platform_zeroize(saltAndHw, sizeof(saltAndHw));
        }

        mbedtls_platform_zeroize(hwSecret, sizeof(hwSecret));
        return ok;
    }

    static bool ReadRawBytes(const char *path, std::vector<uint8_t> &out)
    {
        out.clear();
        File f;
        if (File::Open(f, path, File::READ) != File::SUCCESS) {
            return false;
        }
        u64 sz = f.GetSize();
        if (sz == 0 || sz > 65536) {
            f.Close();
            return false;
        }
        out.resize((size_t)sz);
        int r = f.Read(out.data(), (u32)sz);
        f.Close();
        if (r != File::SUCCESS) {
            mbedtls_platform_zeroize(out.data(), out.size());
            out.clear();
            return false;
        }
        return true;
    }

    static bool WriteRawBytesAtomic(const char *path, const uint8_t *data, size_t len)
    {
        std::string tmp = std::string(path) + ".tmp";
        File f;
        if (File::Open(f, tmp, File::WRITE | File::CREATE | File::TRUNCATE) != File::SUCCESS) {
            return false;
        }
        bool ok = (f.Write(data, (u32)len) == File::SUCCESS);
        f.Flush();
        f.Close();
        if (!ok) {
            File::Remove(tmp);
            return false;
        }
        if (File::Exists(path) == 1) {
            File::Remove(path);
        }
        if (File::Rename(tmp, path) != File::SUCCESS) {
            File::Remove(tmp);
            return false;
        }
        return true;
    }

    static bool PromptForPinInput(const std::string &title, std::string &outPin, size_t minLen = 1)
    {
        outPin.clear();
        Keyboard kbd(title);
        kbd.SetMaxLength(16);
        kbd.CanAbort(true);
        if (kbd.Open(outPin) < 0 || outPin.size() < minLen) {
            WipeString(outPin);
            return false;
        }
        return true;
    }

    static bool DecryptBufferWithPin(const std::vector<uint8_t> &raw, const char *domain,
                                     const std::string &pin, std::string &outPlaintext)
    {
        if (raw.size() < kTotalHeaderSize) return false;
        if (std::memcmp(raw.data(), kMagic, 4) != 0) return false;
        if (raw[4] != kFormatVersion) return false;

        bool fileUsesPin = (raw[5] & kFlagPinEnabled) != 0;
        const uint8_t *salt  = raw.data() + 8;
        const uint8_t *nonce = raw.data() + 8 + kSaltSize;
        const uint8_t *tag   = raw.data() + kAadHeaderSize;
        const uint8_t *ct    = raw.data() + kTotalHeaderSize;
        size_t ctLen         = raw.size() - kTotalHeaderSize;

        uint8_t key[32];
        if (!DeriveFileKey(domain, salt, fileUsesPin, pin, key)) {
            mbedtls_platform_zeroize(key, sizeof(key));
            return false;
        }

        std::vector<uint8_t> aad(kAadHeaderSize + (domain ? std::strlen(domain) : 0));
        std::memcpy(aad.data(), raw.data(), kAadHeaderSize);
        if (domain) {
            std::memcpy(aad.data() + kAadHeaderSize, domain, std::strlen(domain));
        }

        std::string plain(ctLen, '\0');
        mbedtls_chachapoly_context cp;
        mbedtls_chachapoly_init(&cp);
        int rc = -1;
        if (mbedtls_chachapoly_setkey(&cp, key) == 0) {
            rc = mbedtls_chachapoly_auth_decrypt(
                &cp, ctLen, nonce,
                aad.data(), aad.size(),
                tag, ct,
                ctLen > 0 ? (unsigned char *)&plain[0] : nullptr);
        }
        mbedtls_chachapoly_free(&cp);
        mbedtls_platform_zeroize(key, sizeof(key));

        if (rc != 0) {
            WipeString(plain);
            return false;
        }
        outPlaintext = std::move(plain);
        return true;
    }

    static bool EncryptBufferWithPin(const char *domain, const std::string &plaintext,
                                     bool usePin, const std::string &pin,
                                     std::vector<uint8_t> &outRaw)
    {
        uint8_t salt[kSaltSize];
        uint8_t nonce[kNonceSize];
        if (!GenerateRandom(salt, sizeof(salt)) || !GenerateRandom(nonce, sizeof(nonce))) {
            mbedtls_platform_zeroize(salt, sizeof(salt));
            mbedtls_platform_zeroize(nonce, sizeof(nonce));
            return false;
        }

        uint8_t key[32];
        if (!DeriveFileKey(domain, salt, usePin, pin, key)) {
            mbedtls_platform_zeroize(salt, sizeof(salt));
            mbedtls_platform_zeroize(nonce, sizeof(nonce));
            mbedtls_platform_zeroize(key, sizeof(key));
            return false;
        }

        outRaw.resize(kTotalHeaderSize + plaintext.size());
        std::memcpy(outRaw.data(), kMagic, 4);
        outRaw[4] = kFormatVersion;
        outRaw[5] = usePin ? kFlagPinEnabled : 0;
        outRaw[6] = 0;
        outRaw[7] = 0;
        std::memcpy(outRaw.data() + 8, salt, kSaltSize);
        std::memcpy(outRaw.data() + 8 + kSaltSize, nonce, kNonceSize);

        std::vector<uint8_t> aad(kAadHeaderSize + (domain ? std::strlen(domain) : 0));
        std::memcpy(aad.data(), outRaw.data(), kAadHeaderSize);
        if (domain) {
            std::memcpy(aad.data() + kAadHeaderSize, domain, std::strlen(domain));
        }

        mbedtls_chachapoly_context cp;
        mbedtls_chachapoly_init(&cp);
        int rc = -1;
        if (mbedtls_chachapoly_setkey(&cp, key) == 0) {
            rc = mbedtls_chachapoly_encrypt_and_tag(
                &cp, plaintext.size(), nonce,
                aad.data(), aad.size(),
                plaintext.empty() ? nullptr : (const unsigned char *)plaintext.data(),
                plaintext.empty() ? nullptr : (outRaw.data() + kTotalHeaderSize),
                outRaw.data() + kAadHeaderSize);
        }
        mbedtls_chachapoly_free(&cp);
        mbedtls_platform_zeroize(salt, sizeof(salt));
        mbedtls_platform_zeroize(nonce, sizeof(nonce));
        mbedtls_platform_zeroize(key, sizeof(key));

        if (rc != 0) {
            mbedtls_platform_zeroize(outRaw.data(), outRaw.size());
            outRaw.clear();
            return false;
        }
        return true;
    }

    static bool EnsureUnlockedForWrite(bool allowPrompt)
    {
        LoadPinConfig();
        if (!s_pinCfg.pinEnabled) return true;
        if (!s_sessionPin.empty()) return true;
        if (!allowPrompt) return false;

        // If an encrypted file already exists, verify PIN against it
        const char *probePath = nullptr;
        const char *probeDomain = nullptr;
        if (HasStoredFile(kAnkiPath)) {
            probePath = kAnkiPath;
            probeDomain = "anki";
        } else if (HasStoredFile(kPskPath)) {
            probePath = kPskPath;
            probeDomain = "psk";
        }

        if (probePath) {
            std::string dummy;
            bool ok = ReadFile(probePath, probeDomain, dummy, true);
            WipeString(dummy);
            return ok;
        }

        std::string pin;
        if (!PromptForPinInput("Enter Credential PIN:", pin, 4)) {
            return false;
        }
        s_sessionPin = pin;
        WipeString(pin);
        return true;
    }

} // anonymous namespace

    bool HasStoredFile(const char *path)
    {
        if (!path || !*path) return false;
        if (File::Exists(path) != 1) return false;
        File f;
        if (File::Open(f, path, File::READ) != File::SUCCESS) return false;
        u64 sz = f.GetSize();
        f.Close();
        return sz > 0;
    }

    bool IsPinEnabled(void)
    {
        LoadPinConfig();
        return s_pinCfg.pinEnabled;
    }

    bool IsPinLocked(void)
    {
        LoadPinConfig();
        return s_pinCfg.pinEnabled && s_sessionPin.empty();
    }

    void LockSession(void)
    {
        WipeString(s_sessionPin);
    }

    bool ReadFile(const char *path, const char *domain, std::string &outPlaintext, bool allowPinPrompt)
    {
        WipeString(outPlaintext);
        std::vector<uint8_t> raw;
        if (!ReadRawBytes(path, raw)) {
            return false;
        }

        // Legacy plaintext migration path
        if (raw.size() < 4 || std::memcmp(raw.data(), kMagic, 4) != 0) {
            outPlaintext.assign((const char *)raw.data(), raw.size());
            mbedtls_platform_zeroize(raw.data(), raw.size());
            LoadPinConfig();
            if (!s_pinCfg.pinEnabled || !s_sessionPin.empty()) {
                WriteFile(path, domain, outPlaintext);
            }
            return true;
        }

        if (raw.size() < kTotalHeaderSize) {
            mbedtls_platform_zeroize(raw.data(), raw.size());
            return false;
        }

        bool fileUsesPin = (raw[5] & kFlagPinEnabled) != 0;
        if (!fileUsesPin) {
            bool ok = DecryptBufferWithPin(raw, domain, "", outPlaintext);
            mbedtls_platform_zeroize(raw.data(), raw.size());
            return ok;
        }

        if (!s_sessionPin.empty()) {
            if (DecryptBufferWithPin(raw, domain, s_sessionPin, outPlaintext)) {
                mbedtls_platform_zeroize(raw.data(), raw.size());
                return true;
            }
            WipeString(s_sessionPin);
        }

        if (!allowPinPrompt) {
            mbedtls_platform_zeroize(raw.data(), raw.size());
            return false;
        }

        for (int attempt = 0; attempt < 3; ++attempt) {
            std::string title = (attempt == 0)
                ? "Enter Credential PIN:"
                : "Incorrect PIN. Try again:";
            std::string pin;
            if (!PromptForPinInput(title, pin, 1)) {
                break;
            }
            if (DecryptBufferWithPin(raw, domain, pin, outPlaintext)) {
                s_sessionPin = pin;
                WipeString(pin);
                mbedtls_platform_zeroize(raw.data(), raw.size());
                return true;
            }
            WipeString(pin);
        }

        mbedtls_platform_zeroize(raw.data(), raw.size());
        return false;
    }

    bool WriteFile(const char *path, const char *domain, const std::string &plaintext)
    {
        LoadPinConfig();
        if (s_pinCfg.pinEnabled && !EnsureUnlockedForWrite(true)) {
            return false;
        }

        std::vector<uint8_t> raw;
        if (!EncryptBufferWithPin(domain, plaintext, s_pinCfg.pinEnabled, s_sessionPin, raw)) {
            return false;
        }

        bool ok = WriteRawBytesAtomic(path, raw.data(), raw.size());
        mbedtls_platform_zeroize(raw.data(), raw.size());
        return ok;
    }

    bool RemoveFile(const char *path)
    {
        if (!path || !*path) return false;
        if (File::Exists(path) != 1) return true;
        return File::Remove(path) == File::SUCCESS;
    }

    void MaybePromptFirstTimePin(void)
    {
        LoadPinConfig();
        if (s_pinCfg.pinPrompted) {
            return;
        }

        std::vector<std::string> opts = {
            "Set & Enable PIN",
            "No Thanks (Device Encryption Only)"
        };
        Keyboard kbd(
            "Protect Stored Credentials with a PIN?\n"
            "Your AnkiWeb login & server PSK are encrypted and bound to this 3DS.\n"
            "Add a PIN to also protect them if this 3DS is lost/stolen?",
            opts);
        kbd.CanAbort(true);
        int choice = kbd.Open();
        s_pinCfg.pinPrompted = true;
        SavePinConfig();

        if (choice == 0) {
            ConfigurePinInteractive(true);
        }
    }

    bool ConfigurePinInteractive(bool enablingFromPrompt)
    {
        LoadPinConfig();

        std::string existingAnki, existingPsk;
        bool hasAnki = HasStoredFile(kAnkiPath);
        bool hasPsk = HasStoredFile(kPskPath);

        if (hasAnki && !ReadFile(kAnkiPath, "anki", existingAnki, true)) {
            if (!enablingFromPrompt) {
                MessageBox("Cancelled", "Could not unlock existing credentials.")();
            }
            return false;
        }
        if (hasPsk && !ReadFile(kPskPath, "psk", existingPsk, true)) {
            WipeString(existingAnki);
            if (!enablingFromPrompt) {
                MessageBox("Cancelled", "Could not unlock existing credentials.")();
            }
            return false;
        }

        std::string newPin, confirmPin;
        if (!PromptForPinInput("Enter new Credential PIN (4-16 chars):", newPin, 4)) {
            WipeString(existingAnki);
            WipeString(existingPsk);
            return false;
        }
        if (!PromptForPinInput("Confirm new Credential PIN:", confirmPin, 4)) {
            WipeString(newPin);
            WipeString(existingAnki);
            WipeString(existingPsk);
            return false;
        }
        if (newPin != confirmPin) {
            WipeString(newPin);
            WipeString(confirmPin);
            WipeString(existingAnki);
            WipeString(existingPsk);
            MessageBox("PIN Mismatch", "PIN entries did not match. Credential PIN was not changed.")();
            return false;
        }
        WipeString(confirmPin);

        s_pinCfg.pinEnabled = true;
        s_pinCfg.pinPrompted = true;
        s_sessionPin = newPin;
        WipeString(newPin);
        SavePinConfig();

        bool ok = true;
        if (hasAnki) ok = ok && WriteFile(kAnkiPath, "anki", existingAnki);
        if (hasPsk)  ok = ok && WriteFile(kPskPath, "psk", existingPsk);
        WipeString(existingAnki);
        WipeString(existingPsk);

        if (ok) {
            OSD::Notify("Credential PIN enabled!", Color::Green);
        } else {
            MessageBox("Error", "Failed to re-encrypt one or more credential files.")();
        }
        return ok;
    }

    bool DisablePinInteractive(void)
    {
        LoadPinConfig();
        if (!s_pinCfg.pinEnabled) return true;

        std::string existingAnki, existingPsk;
        bool hasAnki = HasStoredFile(kAnkiPath);
        bool hasPsk = HasStoredFile(kPskPath);

        if (hasAnki && !ReadFile(kAnkiPath, "anki", existingAnki, true)) {
            MessageBox("Cancelled", "Incorrect PIN or cancelled.")();
            return false;
        }
        if (hasPsk && !ReadFile(kPskPath, "psk", existingPsk, true)) {
            WipeString(existingAnki);
            MessageBox("Cancelled", "Incorrect PIN or cancelled.")();
            return false;
        }

        s_pinCfg.pinEnabled = false;
        s_pinCfg.pinPrompted = true;
        WipeString(s_sessionPin);
        SavePinConfig();

        bool ok = true;
        if (hasAnki) ok = ok && WriteFile(kAnkiPath, "anki", existingAnki);
        if (hasPsk)  ok = ok && WriteFile(kPskPath, "psk", existingPsk);
        WipeString(existingAnki);
        WipeString(existingPsk);

        if (ok) {
            OSD::Notify("Credential PIN disabled (device encryption active).", Color::Green);
        } else {
            MessageBox("Error", "Failed to re-encrypt one or more credential files.")();
        }
        return ok;
    }

} // namespace CredStore
