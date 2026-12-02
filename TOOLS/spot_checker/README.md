# `spot_checker` — Statistical Hotspot & Surgical VN Translation Spot-Checker

`spot_checker` is a levelized, game-agnostic C++17 tool that scans visual novel script corpora (`<game_dir>/script_output/translated_text.json`) for statistical translation weaknesses and dispatches surgical sliding-window passes to `gemini-4-carbon` (`thinkingLevel: "MEDIUM"`, `responseMimeType: "application/json"`; `argon` model IDs are disallowed).

## Architecture & Component Layout

- **`spot_checker_foundation` (`L1..L3`)**: `common/` (`status`, `utf8_text`, `win32_cli_env`), `domain/` (`spot_check_types`, `vn_line_syntax`, `tone_glossary`), pure boundary protocols in `ports/` (`ILlmTransport`, `IFileStore`, `ICryptSync`, `IClock`, `ILogSink`), and `storage/` (`json_format_style`, `script_repository` with ordered `translation_cache_*.json` sync and pre-image atomic rollback).
- **`spot_checker_argon_client` (`L3..L4`)**: Thin `StatusOr` adapters (`client/argon_wire_codec`, PIMPL `client/argon_client`) delegating Gemini wire JSON and Windows `ROOT` X.509 TLS transport to shared `vn::llm_client` (`tools/llm_client`).
- **`spot_checker_ollama_client` (`L3..L4`)**: Local Ollama path/layout auto-detector (`client/ollama_path_resolver`), pure `/api/tags` & `/api/chat` wire codec (`client/ollama_wire_codec`), and PIMPL `OllamaClient` (`client/ollama_client`) managing ephemeral loopback `ollama.exe serve` processes inside a Win32 Job Object with automatic VRAM cleanup.
- **`spot_checker_engine` (`L3..L5`)**:
  - `detector/` (`weakness_signals`, PIMPL `hotspot_detector`, `h_scene_dumper`): Pellegrino script-weighted Gale-Church OLS length Z-scores, six JP->EN discourse trap signals, sustained multi-line H-scene span barriers and offline per-interval JSON dumping, per-script Page CUSUM + Gaussian KDE + $O(N)$ NMS, and hybrid adaptive contagion.
  - `checker/` (`window_planner`, `prompt_codec`, `fix_validator`, `spot_check_checkpoint`, PIMPL `spot_checker`, PIMPL `interval_translator`): Stage 1 packed GEMBA-MQM Radar (`6` passages/call), Stage 2 suspect-locked repair, progressive refusal recovery (`BLOCK_NONE`, QA framing, context-stripped retry, bisection, `blocked_spans` with `--model` re-queue), post-edit validation, and offline chunked local Ollama interval translation (`translated_intervals/`).
- **`01_spot_check` (`L6`, `apps/spot_check_main.cpp`)**: Thin CLI composition root.

## Build & Test Pyramid

Tests live under `tests/UT/<component>/`, `tests/COMPONENT/<component>/`, and `tests/SYSTEM/<kind>/`, each wired via `add_subdirectory(...)` from the root `CMakeLists.txt`:

```powershell
python tools/spot_checker/build.py --test --install   # Build + stage 01_spot_check.exe + offline UT/CT/ST (0 API calls)
python tools/spot_checker/build.py --test --live-api  # Include budget-capped live gemini-4-carbon ST gate
```

## CLI Usage (`01_spot_check.exe`)

```powershell
# Default production run (hotspot mode, 20 Radar calls, up to 400 windows, auto-applies + syncs .enc)
<repo_root>\tools\spot_checker\build\install\bin\01_spot_check.exe --game <game_name>

# Offline statistical scan / H-scene interval dump (0 API calls) / linear dry-run / offline checkpoint apply
<repo_root>\tools\spot_checker\build\install\bin\01_spot_check.exe --game-dir <game_dir> --scan-only --out <report.json>
<repo_root>\tools\spot_checker\build\install\bin\01_spot_check.exe --game <game_name> --dump-h-scenes
<repo_root>\tools\spot_checker\build\install\bin\01_spot_check.exe --game <game_name> --mode linear --offset 120 --window 40 --max-windows 1 --dry-run
<repo_root>\tools\spot_checker\build\install\bin\01_spot_check.exe --game <game_name> --apply

# Offline local Ollama translation of dumped H-scene intervals (relative or absolute paths, 0 cloud calls)
<repo_root>\tools\spot_checker\build\install\bin\01_spot_check.exe --local-llm tools/local_llm --intervals <game_dir>/script_output/h_scenes
```

| Option | Description |
|---|---|
| `--help, -h` | Show help message and exit (`0`). |
| `--game <name>` / `--game-dir <path>` | Target game folder under `<repo_root>` or explicit `<game_dir>` (mutually exclusive). |
| `--mode <hotspot\|linear>` / `--offset <N>` | Window selection mode (`hotspot` default; `--offset >= 0` implies `linear`). |
| `--scan-only` / `--dry-run` / `--apply` / `--dump-h-scenes` | Offline scan (`0` API calls), checkpoint-only LLM pass, offline artifact apply, or offline per-interval H-scene JSON dump (prefers `extracted_text.json`, falls back to `translated_text.json`; mutually exclusive). |
| `--local-llm <path>` / `--intervals <dir>` / `--local-model <id>` | Offline local Ollama interval translator (`0` cloud calls; no `--game` or `GEMINI_API_KEY` needed). Accepts relative/absolute portable Ollama bundle dir, `models/` dir, `ollama.exe`, manifest file, or `http://127.0.0.1:<port>` URL; writes translated JSONs + `index.json` into `<intervals>/translated_intervals/` while leaving source intervals read-only. `--local-model` is only needed if multiple models are installed. |
| `--out <path>` / `--model <id>` / `--thinking-level <L>` | Override output path (`argon_spot_check.json`, `--scan-only` report, or `--dump-h-scenes` directory — default `<game_dir>/script_output/h_scenes/`); set Gemini model ID (`gemini-4-carbon` default; `argon` disallowed; changing `--model` re-queues `blocked_spans`) and thinking level (`MEDIUM` default; `MINIMAL`, `LOW`, `MEDIUM`, `HIGH` — `MEDIUM` and `HIGH` raise `maxOutputTokens` to `65536`). |
| `--radar-calls <N>` / `--window <N>` / `--max-windows <N>` | Stage 1 Radar calls (`6` passages/call, default `20`), lines/window (`40`), max Stage 2 windows (`400`, `0` = all). |
| `--max-budget-eur <EUR>` | Maximum estimated EUR spend for this run (`0` = unlimited; stops cleanly with checkpoint saved; cloud runs only). |
| `--z-threshold <Z>` / `--min-confidence <C>` | Minimum hotspot Z-score (`0.0`) and LLM confidence gate in `(0.0, 1.0]` (`0.85`). |
| `--lock-non-suspects` / `--include-h-scenes` / `--fix-punctuation` | Lock non-flagged lines, include sustained H-scenes, or enable punctuation/romaji-note fixes. |

## Adapting for Custom Games & LLM Agents

- **Custom game JSONs (`0` C++ changes)**: Point `--game-dir <game_dir>` at `<game_dir>/script_output/translated_text.json` formatted as `{ "<file>": [{"jp":"...","en":"..."}] }`, `{ "<file>": {"strings": [...]} }`, `{ "<file>": {"lines": [...]} }`, or wrapped in `{"scripts": {...}}` (entry keys: `"text"`/`"content"`/`"jp"`, `"translated"`/`"translation"`/`"en"`, optional `"speaker"`/`"speaker_en"`/`"type"`). Add an optional `<game_dir>/TONE_OF_NOVEL.md` glossary/voice guide, set `GEMINI_API_KEY` in the environment or `%USERPROFILE%\.gemini\.env`, and rebuild/deploy your game's runtime table (e.g., `02_build_tsv.exe` + `python build.py --deploy --game-dir <install>`) after `01_spot_check.exe` updates `script_output/*.json`.
- **Swapping LLM providers (Claude, OpenAI, local Ollama/vLLM)**: Implement `ILlmTransport::generate(const LlmRequest&)` (`src/ports/llm_transport.h`) and pass it via `SpotCheckerDependencies::transport` into `SpotChecker::create(...)` in `src/apps/spot_check_main.cpp`; `detector/`, `checker/`, and `storage/` require zero modifications.
- **External git clone testing**: `python tools/spot_checker/build.py --test` runs 100% offline (`0` API calls) without needing `translations_key.txt` or `GEMINI_API_KEY`.
