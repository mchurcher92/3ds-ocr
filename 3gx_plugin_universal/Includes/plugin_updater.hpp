#ifndef PLUGIN_UPDATER_HPP
#define PLUGIN_UPDATER_HPP

namespace PluginUpdater
{
    struct Config {
        const char *variantId;             // "full", "slim", "homebrew", "n3ds_offline", "o3ds_offline"
        const char *variantLabel;          // Human-readable name
        const char *currentVersion;        // e.g. "1.0.0"
        bool isOfflinePlugin;              // true for n3ds_offline / o3ds_offline
        void (*releaseOfflineAssets)(void); // optional callback before overwriting /luma/ocr_offline/*
        bool *outReloadPayload;            // optional: set true if hot-reloadable payload was updated
    };

    void CheckForUpdatesInteractive(const Config &cfg);
}

#endif // PLUGIN_UPDATER_HPP
