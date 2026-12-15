#ifndef CRED_STORE_HPP
#define CRED_STORE_HPP

#include <string>

namespace CredStore
{
    bool ReadFile(const char *path, const char *domain, std::string &outPlaintext, bool allowPinPrompt);
    bool WriteFile(const char *path, const char *domain, const std::string &plaintext);
    bool RemoveFile(const char *path);
    bool HasStoredFile(const char *path);

    bool IsPinEnabled(void);
    bool IsPinLocked(void);
    void MaybePromptFirstTimePin(void);
    bool ConfigurePinInteractive(bool enablingFromPrompt = false);
    bool DisablePinInteractive(void);
    void LockSession(void);
}

#endif // CRED_STORE_HPP
