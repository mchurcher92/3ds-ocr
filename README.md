# Nintendo 3DS Japanese OCR & Translation

Real-time dual-screen Japanese OCR, dictionary lookup, AI/neural translation, and Anki flashcard creation for Nintendo 3DS. Supports both **Standalone Offline / No-Server mode** and **PC Server mode**.

> **Hardware Support (Universal Build):**
> - **New 3DS / New 3DS XL / New 2DS XL:** Full **Standalone Offline OCR** + **Online (PC Server)** mode, with fast local Kanji lookup in both modes.
> - **Old 3DS / Old 2DS (Standard 64 MB):** **O3DS Stream** offline mode (SD-streamed weights) + **Online (PC Server)** mode.
> - **Old 3DS / Old 2DS (Mode 3 Extended-Memory Games, e.g. Pokémon Ultra Sun/Moon, Smash Bros, MH4U):** Automatically runs in **Online (PC Server)** mode with fast local Kanji lookup (`kanjidic_offline.bin`).

## Repository Layout

- `3ds_ocr_installer/` — On-console 3DS installer (`.cia` & `.3dsx`) for installing/updating plugins and offline assets directly from GitHub Releases (`installer/fbi_qr_installer.png`).
- `3gx_plugin_universal/` — Universal `2MiB` auto-detect `.3gx` plugin + hot-reloadable `ocr_payload.bin` (`build_universal_plugin.ps1` → `universal/`).
- `3gx_plugin_n3ds_offline/` — Dedicated New 3DS offline `.3gx` plugin + `ocr_payload.bin` (`build_n3ds_offline_plugin.ps1` → `n3ds_offline/`).
- `3gx_plugin_slim/` — Headless slim `.3gx` plugin for Old 3DS / Mode 3 extended-memory games (`build_slim_plugin.ps1` → `slim/`).
- `CTRPluginFramework_Hb/` — Homebrew-compatible CTRPluginFramework library used by `universal` and `n3ds_offline`.
- `ocr_launcher.py` — Desktop GUI launcher (QR code pairing, Paired 3DSes management, live OCR preview, settings, logs).
- `ocr_server.py` — Socket/OCR/translation/Anki backend server.
- `psk_store.py` — Thread-safe per-3DS PSK store and pairing registry (`ocr_psks.json`).
- `dict_updater.py` & `dict_updater_dialog.py` — First-run open-licensed dictionary downloader & in-app Dictionary Updater.
- `git_updater.py` — In-app git update checker and smart server/GUI restart helper.
- `japanese_word_meta.py` — Reading-type (`音読み`/`訓読み`/`熟字訓`) and honorific prefix (`お〜`/`ご〜`) metadata analyzer.
- `anki_dialog.py` & `ui_theme.py` — Configuration dialogs and dark-mode UI helpers.
- `tools/build_offline_assets.py` — Builds the `/luma/ocr_offline/` SD card asset pack (`ocr_det_int8.bin`, `ocr_ppocrv4_int8.bin`, `jmdict_offline.bin`, `kanjidic_offline.bin`, `font_pack.bin`).
- `dictionaries/` — Custom proper-noun glossary (`custom_dict.json`), JLPT, Kangxi radical, position, and kanji component/phonetic metadata (`kanji_components.json`, `radical_positions.json`), plus downloaded open-licensed dictionaries (`jamdict.db`, `KanjiStrokeOrders.ttf`) and optional user-supplied Yomitan `.zip` dictionaries.
- `THIRD_PARTY_LICENSES.md` — Attributions and licenses for open-licensed dictionary datasets and fonts.
- `ocr_models/` — Model charsets/configs (`NDLmoji.yaml`, `japan_dict.txt`, `ppocrv5_dict.txt`, `yomitoku_charset.txt`).

---

## 1. 3DS Installation & Updates

### Option A: FBI QR Code / 3DS OCR Installer (Recommended)
1. Enable **Game Patching** and **Plugin Loader** in Luma3DS (`Select` on boot) — or let the installer enable it for you.
2. Open **FBI** on your 3DS → **Remote Install** → **Scan QR Code** and scan the installer QR code below *(or download `3ds-ocr-installer.3dsx` / `.cia` from [GitHub Releases](https://github.com/mchurcher92/3ds-ocr/releases))*:

![FBI QR Code for 3DS OCR Installer](installer/fbi_qr_installer.png)

3. Launch **3DS OCR Installer** from the HOME Menu (or Homebrew Launcher) and choose your build:
   - **Universal (Recommended):** Auto-detects New 3DS, Old 3DS, and Mode 3 extended-memory games (`default_universal.3gx` + `ocr_payload_universal.bin` + offline assets).
   - **N3DS Offline:** Dedicated New 3DS build (`default_n3ds_offline.3gx` + `ocr_payload_n3ds_offline.bin` + offline assets).
   - **Slim (Online Only):** Minimal headless `.3gx` for PC Server mode only.
4. All downloads are SHA-256 verified against `SHA256SUMS.txt`. Reboot once if the installer newly enabled Luma3DS Plugin Loader.

### Option B: In-Plugin OTA Updates & Hot-Reload
Once installed, you can update without removing your SD card:
1. Press **`Select`** in-game to open the Plugin Menu → **`Check for Plugin Updates`**.
2. Updates download over HTTPS directly from GitHub Releases with multi-stream Range acceleration and SHA-256 verification.
3. You can **switch builds** (Universal / N3DS Offline / Slim) directly from the update screen.
4. **Mid-game Hot-Reload:** Payload updates (`ocr_payload.bin`) can be hot-reloaded on the fly without restarting your game.

### Option C: Manual Install & Building From Source
Prebuilt `.3gx`, `ocr_payload_*.bin`, and `user_param.bin` files are included in `universal/`, `n3ds_offline/`, and `slim/` (and published on [GitHub Releases](https://github.com/mchurcher92/3ds-ocr/releases)).

To compile from source, ensure [Docker](https://www.docker.com/) is running locally (uses `pablomk7/libctrpf:0.8.0` and `devkitpro/devkitarm` — no local `devkitARM` install needed):
- **Universal (`universal/default_universal.3gx` + `ocr_payload_universal.bin`):**
  ```powershell
  .\build_universal_plugin.ps1
  ```
- **N3DS Offline (`n3ds_offline/default.3gx` + `ocr_payload_n3ds_offline.bin`):**
  ```powershell
  .\build_n3ds_offline_plugin.ps1
  ```
- **Slim (`slim/default.3gx` + `slim/user_param.bin`):**
  ```powershell
  .\build_slim_plugin.ps1
  ```
- **3DS OCR Installer (`installer/3ds-ocr-installer.cia` & `.3dsx`):**
  ```powershell
  .\build_installer_cia.ps1
  ```

*(Optional)* Set `$env:GDRIVE_DIR` before running any plugin build script to copy compiled outputs to a sync directory.

---

## 2. In-Game Usage & Controls

1. Press **`R + Start + Select`** *(customizable in the Plugin Menu)* in-game to capture both screens and start OCR.
   - If using **Online (PC Server)** mode for the first time, scan the QR code displayed by `ocr_launcher.py` when prompted.
2. Move the cursor using the **Circle Pad** or **C-Stick** (New 3DS), D-Pad fine-stepping, or by tapping directly on the touchscreen.
3. **Word Lookup Style:** Toggle between strict forward lookup and context-aware word snapping in the Plugin Menu settings.
4. **Grammar / POS Scrolling:** Wrapped conjugation & grammar tags support **D-Pad Left / Right** scrolling when they exceed 3 lines.
5. **Local Kanji Lookup (Offline & Online):** When `kanjidic_offline.bin` and `font_pack.bin` are present on the SD card, kanji inspection runs locally on-console in **both** Offline and Online modes for instant results.

### Using Kanji Lookup
When a word translation popup is open on-screen, you can inspect any kanji in it without losing your current translation:
1. **Open Kanji Details**: Move the cursor over any kanji character in the translation popup and press **`A`** (or tap it directly on the touchscreen). A **Kanji Details** window opens on the **opposite screen** containing:
   - Numbered stroke order diagram (`KanjiStrokeOrders.ttf`)
   - JLPT level, school grade, and frequency rank
   - On (`音`), Kun (`訓`), and Nanori (`名`) readings
   - Stroke count, radical, kanji components, and phonetic sound clues
   - English meanings (from Kanjidic)
2. **Scroll**: Use **D-Pad Up / Down** to scroll through long reading lists and meanings.
3. **Add to Anki**: Press **`X`** *(or your configured Anki keybind)* while the Kanji Details window is open to create an Anki flashcard for that kanji.
4. **Close**: Press **`B`** (or tap a non-kanji area) to close Kanji Details and return to your word popup. Press **`B`** again to close the word popup.

---

## 3. Standalone Offline / No-Server Mode

### On-Device Features
- **Neural OCR on-console:** INT8 DBNet text detection (`ocr_det_int8.bin`) + PP-OCRv4 recognition (`ocr_ppocrv4_int8.bin`) with background full-screen caching and region selection reuse.
- **Offline Dictionary & Kanji Lookup:** Packed JMdict + JMnedict + Kanjidic2 + custom glossary (`jmdict_offline.bin`, `kanjidic_offline.bin`, `font_pack.bin`) with morphological deinflection, de-rendaku, reading-type/honorific tags (`音読み`/`訓読み`/`熟字訓`/`お〜`/`ご〜`), POS-aware region glossing, and Kanji Details with stroke-order diagrams.
- **Direct Anki Upload (No PC OCR Server Required):** Supports **AnkiWeb Only**, **AnkiConnect Only** (LAN directly to Anki Desktop), **AnkiWeb → Connect**, and **Connect → AnkiWeb**, with duplicate checking, full dual-screen JPEG screenshots, per-game deck names, and an SD card offline queue (`/luma/ocr_offline/anki_queue.jsonl`).
  - *AnkiConnect LAN note:* Direct 3DS → AnkiConnect uploads require setting `"webBindAddress": "0.0.0.0"` in AnkiConnect's add-on config on your PC (its default `127.0.0.1` rejects LAN connections from the 3DS) and allowing port `8765` through your firewall.

### Offline Asset Setup
- **Via Installer (Recommended):** The 3DS OCR Installer downloads all required `/luma/ocr_offline/` assets directly from GitHub Releases.
- **Manual / Custom Build:** Generate `/luma/ocr_offline/` on your PC *(requires `pip install -r requirements.txt` and base assets `dictionaries/jamdict.db`, `dictionaries/KanjiStrokeOrders.ttf`, and `ocr_models/japan_PP-OCRv4_rec.onnx` downloaded via `ocr_launcher.py`)*:
  ```bash
  python tools/build_offline_assets.py
  ```
  Then copy `n3ds_offline/sd_pack/luma/ocr_offline/` to `/luma/ocr_offline/` on your 3DS SD card.

### Custom / Game-Specific User Dictionaries (Optional)
Add your own terms directly on the SD card without rebuilding `jmdict_offline.bin`:
- **Global (all games):** `/luma/ocr_offline/user_dicts/global.tsv`
- **Per-game (auto-loaded by Title ID):** `/luma/ocr_offline/user_dicts/<TitleID>.tsv` *(e.g. `00040000001B5100.tsv`; per-game entries take priority over `global.tsv` and JMdict)*

Each line is UTF-8 tab-separated (blank lines and `#` comments are ignored; use `\n` for line breaks in the gloss):
```tsv
surface	reading	pos	gloss
ミアレシティ	みあれしてぃ	Location	Lumiose City
```
*(2-column `surface<TAB>gloss` and 3-column `surface<TAB>reading<TAB>gloss` rows are also supported.)*

---

## 4. PC Server Setup (Online Mode)

### Prerequisites & Install
- Python 3.10+ (with Tkinter, included in standard Windows/macOS installers)
- *(Optional)* Tesseract OCR, Ollama (local LLM translation), or Anki Desktop + AnkiConnect (`127.0.0.1:8765`)
```bash
pip install -r requirements.txt
```

### Configuration (Optional)
Copy the example config files if you want to customize settings before launching, or configure them directly inside the GUI:
- `anki_config.example.json` → `anki_config.json`
- `anki_credentials.example.json` → `anki_credentials.json` *(only needed for direct AnkiWeb sync)*
- `gemini_credentials.example.json` → `gemini_credentials.json` *(or set `GEMINI_API_KEY` / `GEMINI_FALLBACK_API_KEY` environment variables)*

> Per-3DS pre-shared encryption keys are managed automatically in `ocr_psks.json`.

### Run
```bash
python ocr_launcher.py
```
*(Or run the backend directly with `python ocr_server.py`.)*

### Dictionaries, Local OCR Models & First-Run Setup
- **Automatic First-Run Setup**: On first launch, if core open-licensed dictionaries (`jamdict.db`, `KanjiStrokeOrders.ttf`) or recommended local OCR models (`japan_PP-OCRv4_rec.onnx`, `ndlocr_parseq_16x384.onnx`) are missing, the launcher opens the **First-Run Setup** dialog to download them from their official upstream sources with SHA-256 verification.
- **Built-In Updater**: Click **Update Dicts & Models...** in the launcher at any time to download or refresh dictionaries and local OCR models.
- **Optional (Bring Your Own Yomitan Dictionaries)**: Drop any Yomitan-format `.zip` dictionary you already own into `dictionaries/` and click **Reload Dictionaries**.
- See [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) for full attributions and licenses.

### Optional: Build Standalone Launcher Executable
```bash
pyinstaller OCR_Server.spec
```
Output is written to `dist/OCR_Server.exe`.

---

## 5. Multi-User Mode, Per-3DS Pairing & SD Credential Security

Multiple 3DS consoles can connect concurrently to the same server, each with its own encryption key and AnkiWeb account.

### Per-3DS PSKs & QR Pairing
- Each 3DS receives its own 256-bit pre-shared key stored in `ocr_psks.json`.
- When a 3DS scans the QR code in the launcher GUI, it immediately pings the server over the encrypted channel with its System Settings nickname, hardware model, and hardware-unique console ID.
- Open the **Paired 3DSes** tab in `ocr_launcher.py` to view, **Rename**, or **Invalidate PSK** for any paired console.

### Encrypted SD Card Credentials
- Paired PSKs and AnkiWeb credentials stored on the SD card (`/luma/ocr_anki.txt`, `/luma/ocr_psk.txt`) are encrypted with a **device- and plugin-bound key** (and optional user PIN prompt on first login/sync) so they cannot be read off the SD card on another console or PC.

### Server Mode: Single 3DS vs. Multiple 3DS
In the launcher's **Dictionaries & Anki Sync** card, switch **Server Mode** (`multi_user_mode` in `anki_config.json`):
- **Single 3DS** *(default)*: Uses the server's configured Anki Desktop (AnkiConnect) or AnkiWeb login unless the connecting 3DS has set its own AnkiWeb credentials.
- **Multiple 3DS**: Ignores the server's Anki login completely. Each connecting 3DS uses its own AnkiWeb credentials (synced through isolated per-account mirrors under `anki_sync/users/<hash>/`).

### Setting AnkiWeb Login on the 3DS
- **Universal / N3DS Offline builds:** Press **`Select`** to open the Plugin Menu → **`AnkiWeb Login: [...]`**.
- **Slim build / Mid-session (all builds):** Press **`Start + Select + L`** *(or your configured `Slim Menu` hotkey)* to set, update, or clear credentials live.
