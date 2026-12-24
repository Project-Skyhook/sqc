# skyhook-sqc

Standalone 3-VM (`SERVER`, `CLIENT`, `UI`) Respawn Squirrel compiler and static checker built for **Project Skyhook** (Apex Legends Season 3) and fast AI-assisted script iteration.

Compiles all ~924 active script units across all 3 VMs in **~0.4 seconds** without launching `r5apex.exe` or loading a map.

## Exact Native API Dumps (`api/`)

`api/script_api_{server,client,ui}.json` are dumped directly from live `r5apex.exe` + `skyhook-sdk` VMs right before precompilation via `-dumpscriptapi`:

- **SERVER**: 740 native funcs, 52 native classes (1,949 methods), 1,971 constants, 14 native enums
- **CLIENT**: 1,028 native funcs, 40 native classes (1,145 methods), 2,245 constants, 13 native enums
- **UI**: 840 native funcs, 1,805 constants

## Live SDK Native Scanning & Overlays

You no longer need scratch copies of `script_api_*.json` when adding new SDK functions:

- **Auto SDK C++ scan**: `skyhook-sqc` automatically scans sibling `skyhook-sdk/src` (or `--sdk-src <dir>`) for `DEFINE_(SHARED|SERVER|CLIENT|UI|UISERVER|ADMIN)_SCRIPTFUNC_NAMED*` registrations and merges them directly into the matching VM(s). Pass `--no-auto-sdk` to disable.
- **JSON overlays**: Pass `--extra-api <file.json>` (repeatable) or drop `extra_api_{shared,server,client,ui}.json` in `api/` (or `platform/scripts/sqc_extra_api.json`) to layer custom natives without editing the base dumps.

To refresh the base `r5apex.exe` API dumps:
```powershell
F:\ApexSeason3\game\r5apex.exe -dumpscriptapi -windowed -w 1280 -h 720 -novid -multiple +sv_steam_transport 0 +mp_gamemode survival +launchplaylist survival_dev +map mp_rr_olympus
Copy-Item F:\ApexSeason3\game\platform\script_api_*.json F:\ApexSeason3\skyhook-sqc\api\
Remove-Item F:\ApexSeason3\game\platform\script_api_*.json
```

## Usage

```powershell
# Compile all 3 VMs (SERVER, CLIENT, UI) in ~0.4s
F:\ApexSeason3\skyhook-sqc\bin\skyhook-sqc.exe --stats

# Strict check on specific edited file(s) (upgrades runtime enum/method warnings to errors)
F:\ApexSeason3\skyhook-sqc\bin\skyhook-sqc.exe --strict --file mp/_staging_area.gnut

# Check a specific level pack
F:\ApexSeason3\skyhook-sqc\bin\skyhook-sqc.exe --level mp_rr_olympus --strict --file mp_rr_olympus

# Check all 20 installed level packs across all 3 VMs
F:\ApexSeason3\skyhook-sqc\bin\skyhook-sqc.exe --level all --stats

# Machine-readable JSON output (for AI agents / CI)
F:\ApexSeason3\skyhook-sqc\bin\skyhook-sqc.exe --json --strict --file weapons/mp_ability_holopilot.nut
```

## Diagnostic Codes

| Code | Severity | Description |
|------|----------|-------------|
| `SQ001–SQ004` | Error | Preprocessor errors (`#if`/`#elseif`/`#else`/`#endif`) |
| `SQ010–SQ014` | Error | `.rson` script list parse errors or missing script files |
| `SQ100–SQ117` | Error | Lexer & syntax errors (unterminated strings/comments, unmatched brackets/braces, malformed expressions) |
| `SQ201` | Error | Undefined identifier in target VM (catches S21 helpers & cross-VM API leaks like UI-only natives in SERVER) |
| `SQ202` | Warning (`--strict`: Error) | Unknown enum member on native or script enum (e.g. `ePlayerMovementEvents.BEGIN_SLIDE`) |
| `SQ203` | Error | Unknown field on file-local `file` struct |
| `SQ204` | Error | Unknown field on known script `struct` type |
| `SQ205` | Warning (`--strict`: Error) | Unknown native/script entity method in target VM (e.g. `dummy.TakeAllWeapons()`) |
| `SQ206` | Error | `global function Foo` forward declaration has no definition |
| `SQ301` | Error | Wrong argument count on native global function |
| `SQ302` | Error | Wrong argument count on script function |
| `SQ303` | Error | Wrong argument count on native entity method (e.g. 2-arg `CreateMimicPlayerDecoy` in S3) |
| `SQ401` | Error | Type mismatch in variable/const/foreach initialization or assignment |
| `SQ402` | Error | Argument type mismatch on native function, script function, entity method, or `array<T>` method |
| `SQ403` | Error | Cannot use `void` expression as a value |
| `SQ404` | Error | `void` function cannot return a value |
| `SQ405` | Error | Return expression type mismatch (or missing return value in non-`void` function) |
| `SQ406` | Error | Invalid operand types for arithmetic, unary, or bitwise operator |
| `SQ407` | Error | Invalid index type for `array<T>`, `table<K, V>`, `string`, or `vector` |
| `SQ408` | Error | Nullable (`T ornull` / `null`) passed or assigned where non-nullable `T` is expected (requires `expect T(...)`) |

## Building

```powershell
cmake -S F:\ApexSeason3\skyhook-sqc -B F:\ApexSeason3\skyhook-sqc\build -G "Visual Studio 17 2022" -A x64
cmake --build F:\ApexSeason3\skyhook-sqc\build --config Release -j 8
```
