# Project Rules: ESP32-S3 CC-Tool Port (Pure ESP-IDF)

## 1. Scope, Upstream & Target Stack
- **Goal:** Port [AlexClever/ESP32-CC-Tool](https://github.com/AlexClever/ESP32-CC-Tool) (originally targeting `ESP32-C3` via PlatformIO) to `ESP32-S3-SuperMini` using **pure ESP-IDF** (`idf.py` / CMake, strictly NO PlatformIO, NO Arduino framework).
- **Host Board / MCU:** `ESP32-S3-SuperMini` (`ESP32-S3FH4R2`: dual-core Xtensa LX7 up to 240 MHz, **4 MB QSPI Flash**, **2 MB QSPI PSRAM** — strictly `QUAD`/`QSPI`, NEVER `OCTAL`/`OPI`; native USB-C via `GPIO19`/`GPIO20`; 3.3 V non-5V-tolerant GPIO; RGB `WS2812` + LED on `GPIO48`).
- **Target SoCs:** Texas Instruments `CC2530` and `CC2531` (primary targets; preserving upstream compatibility with `CC253x`/`CC254x`), programmed via 2-wire CC Debug Interface (`DD`/`P2.1`, `DC`/`P2.2`, `RESET_N`).
- **Reference Tool / Connector:** `CC-Debugger` (standard TI 10-pin 2×5 debug header, `Target Voltage Sense` pin 2, wiring & LED status conventions).
- **Architecture:** Preserve and adapt upstream modular layout into pure ESP-IDF (`CMakeLists.txt`, `sdkconfig.defaults`, `partitions.csv`, `main/CMakeLists.txt`, `main/Kconfig.projbuild`, `main/` C++ sources, `main/web/` embedded via `EMBED_FILES` / `EMBED_TXTFILES` or partition storage):
  - `cc_lowlevel` (bit-banging CC Debug GPIO timing layer);
  - `chip_ops` (Flash erase/DMA write/verify, Intel HEX & `.bin`, backup, `DBGLOCK`, IEEE MAC, debugger/disassembler);
  - `wifi_manager` (Wi-Fi AP/STA);
  - `web_server` + `web/` (embedded HTTP/WebSocket UI).
- **Build & Tooling Constraints:**
  - Build strictly with native ESP-IDF (`idf.py set-target esp32s3`, `idf.py build`, `idf.py flash monitor`).
  - Configure host pins (`DC`, `DD`, `RESET_N`, optional `LED` / target power / `VSENSE`) and Wi-Fi defaults declaratively via `main/Kconfig.projbuild` and `sdkconfig.defaults` (never hardcode ESP32-C3 pin numbers).
  - Default console: `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` (native USB-C on SuperMini, avoiding `USBOTG-4289`).
- **Language Policy:** Agent files (`AGENTS.md`, `.agents/**`) are English-only. User documentation (`README.md`, `docs/`), code comments, and reports are strictly in Russian.

## 2. Mandatory Datasheet Library Grounding
- Follow `.agents/rules/datasheets.md` for every pinout, electrical limit, strapping-pin, register, timing, protocol, and errata fact.
- **Single Source of Truth:** Local datasheet library managed by the global `datasheet-librarian` skill (queried strictly via `datasheet-worker`, Mode A; never hardcode host-specific filesystem paths in this repository).
- **Indexed Component Map (already available in the library):**
  - `ESP32-S3-SuperMini` — board datasheet (`Rev3`), safe castellated GPIOs, strapping (`GPIO0`/`GPIO46`), `GPIO45` (`VDD_SPI` brick hazard), USB-C vs `5V` power hazard, Wi-Fi TX bulk capacitor requirement (`>= 100 uF`), board-relevant errata notes.
  - `ESP32-S3` — Datasheet, TRM (1530 pp.), Hardware Design Guidelines, DevKits Guide, and **SoC Errata v1.4** (`USBOTG-4289`, `CACHE-126`, `RMT-176`/`RMT-897`, `ANALOG-160`, `ADC-183`).
  - `CC2530` — hardware datasheet **plus shared CC253x/4x programming docs** (no file duplication in catalog):
    - `SWRU191F` (*CC253x/4x User's Guide*: Ch. 3 Debug Interface, Ch. 6 Flash Controller, Ch. 8 DMA);
    - `SWRA410` (AN118 *Flash Programming of CC253x/4x Devices*);
    - `SWRA124` (*Debug and Programming Interface Specification* — physical timings & half-duplex `DD` turnaround);
    - `SWRZ031` (*CC2530/CC2531 Silicon Errata*).
  - `CC2531` — hardware datasheet (`CHIP_ID=0xB5`, USB specifics) and cross-referenced summary to `CC2530` & `CC-Debugger`. Always query `CC2530` for shared `SWRU191F`/`SWRA410`/`SWRA124`/`SWRZ031` details alongside `CC2531` for chip-specific differences.
  - `CC-Debugger` — `SWRU197H` (*CC Debugger User's Guide*: 10-pin 2×5 header, `Target Voltage Sense`, wiring to `CC2530`/`CC2531`, LED states, recovery/troubleshooting).
  - *Optional stand components in library:* `E18-ZigBee3`, `TXS0102`, `TXS0108E`, `SI2301`.
- **Pre-Implementation Verification Gate:** Before porting or modifying `cc_lowlevel`, `chip_ops`, `sdkconfig.defaults`, `Kconfig.projbuild`, `partitions.csv`, or GPIO/PSRAM/Wi-Fi/RMT setup, query `datasheet-worker` (`Model="flash"`, `[EFFORT: MEDIUM]` for TRM/AppNote/Errata) and verify every pin, register, opcode, timing bound, and errata workaround against L0/L1/L2 sources.
- **No Guessing Rule:** Never rely on model memory or blindly copy ESP32-C3 GPIO numbers/timing constants from upstream. Verify upstream `cc_lowlevel` / `chip_ops` against `SWRU191F`, `SWRA410`, `SWRA124`, and `SWRZ031`. If an extra document is genuinely needed later (e.g., `SWRU221` for CC2531 USB Dongle), offer to ingest it via `datasheet-ingestor` (`P5`, `Mode B-URL`) only after explicit user confirmation.

## 3. Domain Risk Mapping (Model-Agnostic Slots)
- **Critical Paths** (`pro`, `[EFFORT: MEDIUM|HIGH]`): `main/cc_lowlevel.*` (Xtensa 240 MHz timing calibration, critical sections / core pinning, half-duplex `DD` direction switching per `SWRA124`), `main/chip_ops.*` (Flash erase/DMA write/verify per `SWRA410`, `DBGLOCK` & IEEE MAC `0x780C` preservation, `SWRZ031` errata), `sdkconfig.defaults` / `partitions.csv` (QSPI Flash/PSRAM & `CACHE-126` / `USBOTG-4289` safety), `main/wifi_manager.*` / `main/web_server.*` concurrency with CC Debug.
- **Routine Paths** (`flash`, `[EFFORT: LOW|MEDIUM]`, escalation to `pro` forbidden): `main/web/` static UI tweaks, unit tests, `CMakeLists.txt` boilerplate, `README.md`, Russian docs (`docs/`).
- **Datasheet Lookups** (`datasheet-worker`, P3M): `flash_lite` (`[EFFORT: LOW]`) for cards/pinouts; escalate to `flash` (`[EFFORT: MEDIUM]`) for `SWRU191F`, `SWRA410`, `SWRA124`, `ESP32-S3_TRM.pdf`, `ESP32-S3_Errata_v1.4.pdf`.

## 4. Documentation Sync
- Keep `README.md` and `docs/` (pinout mapping `ESP32-S3-SuperMini` ↔ 10-pin TI Debug Header / `CC2530` / `CC2531`, pure ESP-IDF build/flash steps, `menuconfig` options, differences from upstream `ESP32-C3` version, and errata notes) synchronized with every change.

## 5. Operational Scripts (Context & Permission Hygiene)
- Always prefer the dedicated wrapper scripts in `scripts/` over manual shell chains (`source ... && idf.py ...`) or ad-hoc `curl` commands so each tool stays prefix-matchable for approvals and outputs compact summaries while routing verbose logs to `build/logs/`:
  - `./scripts/build.sh` — build firmware (auto-activates ESP-IDF silently, writes `build/logs/build.log`).
  - `./scripts/flash_usb.sh` — flash via USB-Serial/JTAG (supports `--list-ports`, `--app-only`, `--capture-boot <sec>`).
  - `./scripts/flash_ota.py` — OTA upload via `POST /api/ota` with binary header pre-flight and slot-switch verification (`--dry-run` supported).
  - `./scripts/test_api.py` — automated HTTP API and Debug API checks (`--readonly`, `--with-target`, `--with-dump`, `--json`).
  - `./scripts/test_mcp.py` — automated MCP server checks plus `--list-tools` and `--call <tool> --args '<json>'`.
- Never read `.env` into agent context to extract credentials or pass secrets on the CLI; all `scripts/` tools load `.env` directly without printing passwords.

## 6. Privacy & Public Repository Hygiene
- **Strictly NO personal data in tracked files or Git metadata:** Never commit OS usernames, host-specific paths (`/Users/<name>`, `/home/<name>`, `C:\Users\<name>`), personal email addresses, private local storage/Obsidian paths, real Wi-Fi SSIDs/passwords, real device MAC/IP addresses, or auth tokens.
- Keep all host-specific paths and secrets exclusively in `.env` (gitignored) or external global agent configuration; use portable `~` / `$HOME` and synthetic placeholders in tracked files (e.g., `.env.example`, `README.md`, `docs/`).
- **Allowed anonymized tool references:** Portable, non-host-specific references to local agent tooling and workflows (such as `Obsidian Datasheets/`, `notebooklm`, and `~/.gemini/config/skills/datasheet-librarian/SKILL.md`) are explicitly permitted in `AGENTS.md` and `.agents/**`, provided they never contain OS usernames, absolute host paths, or personal data.
- Keep repository-local Git `user.email` set to a GitHub noreply address (`farmerkz@users.noreply.github.com`) and audit the index before committing.


