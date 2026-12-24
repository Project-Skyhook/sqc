#include "api.hpp"
#include "compiler.hpp"
#include "diagnostic.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    std::string EscapeJson(const std::string& s)
    {
        std::string out;
        out.reserve(s.size() + 8);
        for (char c : s)
        {
            switch (c)
            {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:   out.push_back(c); break;
            }
        }
        return out;
    }

    void PrintHelp()
    {
        std::cout
            << "skyhook-sqc - Standalone 3-VM Respawn Squirrel Compiler & Checker\n\n"
            << "Usage:\n"
            << "  skyhook-sqc [options]\n\n"
            << "Options:\n"
            << "  --platform <dir>         Path to game/platform (default: F:/ApexSeason3/game/platform)\n"
            << "  --api <dir>              Directory with script_api_{server,client,ui}.json (default: <exe>/../api)\n"
            << "  --extra-api <file.json>  Overlay native API JSON file (repeatable; merges functions/classes/enums)\n"
            << "  --sdk-src <dir>          Scan SDK C++ source dir for DEFINE_*_SCRIPTFUNC_NAMED registrations\n"
            << "  --no-auto-sdk            Disable automatic scanning of sibling skyhook-sdk/src\n"
            << "  --vm <server|client|ui|all>  Target VM(s) to compile (default: all)\n"
            << "  --level <map|all>        Also compile scripts/levels/<map>.rson (repeatable, or 'all')\n"
            << "  --extra-script <path>    Also compile an external/unlisted script file in full VM context\n"
            << "  --file <substr>          Filter reported diagnostics to matching file path(s)\n"
            << "  --dev                    Enable DEV/DEVELOPER preprocessor flag\n"
            << "  --strict                 Treat warnings (enum members, entity methods) as errors\n"
            << "  --json                   Output machine-readable JSON diagnostics (ideal for AI tools)\n"
            << "  --stats                  Print per-VM compilation timing and symbol counts\n"
            << "  --max-errors <N>         Cap printed diagnostics (default: 100, 0 = unlimited)\n"
            << "  -h, --help               Show this help\n";
    }
}

int main(int argc, char** argv)
{
    std::string platformDir = "F:/ApexSeason3/game/platform";
    std::string apiDir;
    std::vector<std::string> extraApiFiles;
    std::string sdkSrcDir;
    bool autoSdk = true;
    std::string vmArg = "all";
    std::vector<std::string> levels;
    bool allLevels = false;
    std::vector<std::string> extraScripts;
    std::vector<std::string> fileFilters;
    bool devMode = false;
    bool strictMode = false;
    bool jsonOut = false;
    bool showStats = false;
    int maxErrors = 100;

    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { PrintHelp(); return 0; }
        else if (a == "--platform" && i + 1 < argc) platformDir = argv[++i];
        else if (a == "--api" && i + 1 < argc) apiDir = argv[++i];
        else if (a == "--extra-api" && i + 1 < argc) extraApiFiles.push_back(argv[++i]);
        else if (a == "--sdk-src" && i + 1 < argc) sdkSrcDir = argv[++i];
        else if (a == "--no-auto-sdk") autoSdk = false;
        else if (a == "--vm" && i + 1 < argc) vmArg = argv[++i];
        else if (a == "--level" && i + 1 < argc)
        {
            std::string lvl = argv[++i];
            if (lvl == "all") allLevels = true;
            else levels.push_back(lvl);
        }
        else if (a == "--extra-script" && i + 1 < argc) extraScripts.push_back(argv[++i]);
        else if (a == "--file" && i + 1 < argc) fileFilters.push_back(argv[++i]);
        else if (a == "--dev") devMode = true;
        else if (a == "--strict") strictMode = true;
        else if (a == "--json") jsonOut = true;
        else if (a == "--stats") showStats = true;
        else if (a == "--max-errors" && i + 1 < argc) maxErrors = std::stoi(argv[++i]);
        else
        {
            std::cerr << "Unknown option: " << a << "\n";
            return 2;
        }
    }

    // Default API directory: sibling ../api or ./api next to executable
    if (apiDir.empty())
    {
        fs::path exeDir = fs::weakly_canonical(fs::path(argv[0])).parent_path();
        if (fs::exists(exeDir / "api" / "script_api_server.json"))
            apiDir = (exeDir / "api").string();
        else if (fs::exists(exeDir.parent_path() / "api" / "script_api_server.json"))
            apiDir = (exeDir.parent_path() / "api").string();
        else
            apiDir = "F:/ApexSeason3/skyhook-sqc/api";
    }

    // Auto-detect sibling skyhook-sdk/src if --sdk-src wasn't explicitly passed
    if (sdkSrcDir.empty() && autoSdk)
    {
        fs::path pRoot = fs::weakly_canonical(fs::path(platformDir));
        fs::path cand1 = pRoot.parent_path().parent_path() / "skyhook-sdk" / "src";
        fs::path cand2 = fs::weakly_canonical(fs::path(argv[0])).parent_path().parent_path().parent_path() / "skyhook-sdk" / "src";
        if (fs::exists(cand1)) sdkSrcDir = cand1.string();
        else if (fs::exists(cand2)) sdkSrcDir = cand2.string();
    }

    // Discover all levels if `--level all`
    if (allLevels)
    {
        fs::path lvlDir = fs::path(platformDir) / "scripts" / "levels";
        if (fs::exists(lvlDir))
        {
            for (const auto& entry : fs::directory_iterator(lvlDir))
            {
                if (entry.is_regular_file() && entry.path().extension() == ".rson")
                    levels.push_back(entry.path().stem().string());
            }
            std::sort(levels.begin(), levels.end());
        }
    }

    std::vector<sqc::VMKind> targetVMs;
    if (vmArg == "all")
        targetVMs = { sqc::VMKind::SERVER, sqc::VMKind::CLIENT, sqc::VMKind::UI };
    else if (vmArg == "server") targetVMs = { sqc::VMKind::SERVER };
    else if (vmArg == "client") targetVMs = { sqc::VMKind::CLIENT };
    else if (vmArg == "ui")     targetVMs = { sqc::VMKind::UI };
    else
    {
        std::cerr << "Invalid --vm value: " << vmArg << " (expected server|client|ui|all)\n";
        return 2;
    }

    auto totalStart = std::chrono::steady_clock::now();
    std::vector<sqc::Diagnostic> allDiagnostics;
    std::vector<std::pair<sqc::VMKind, sqc::CompileStats>> vmStats;

    for (sqc::VMKind vm : targetVMs)
    {
        std::string apiPath = apiDir + "/script_api_" + sqc::VMLowerName(vm) + ".json";
        sqc::NativeAPI api;
        api.vm = vm;
        std::string loadErr;
        if (!api.LoadFromJson(apiPath, &loadErr))
        {
            std::cerr << "ERROR: " << loadErr << "\n";
            return 2;
        }

        // Auto-load optional overlay JSONs in --api dir or platform/scripts/sqc_extra_api.json
        std::vector<std::string> autoOverlays = {
            apiDir + "/extra_api_shared.json",
            apiDir + "/extra_api_" + sqc::VMLowerName(vm) + ".json",
            platformDir + "/scripts/sqc_extra_api.json"
        };
        for (const auto& ov : autoOverlays)
        {
            if (fs::exists(ov))
            {
                std::string ovErr;
                if (!api.MergeFromJson(ov, &ovErr))
                    std::cerr << "WARNING: " << ovErr << "\n";
            }
        }
        // User-specified --extra-api overlays
        for (const auto& ov : extraApiFiles)
        {
            std::string ovErr;
            if (!api.MergeFromJson(ov, &ovErr))
            {
                std::cerr << "ERROR: " << ovErr << "\n";
                return 2;
            }
        }
        // Scan live SDK C++ sources for any newly added DEFINE_*_SCRIPTFUNC_NAMED natives
        if (!sdkSrcDir.empty())
        {
            api.LoadFromSdkSourceDir(sdkSrcDir);
        }

        // If `--level all` is set, check each level cleanly in isolation? No:
        // Base scripts + one level at a time prevents cross-level function name collisions
        // (e.g. every map defines its own `MapZones_Register()` or `LevelInit()`!).
        if (allLevels && vm != sqc::VMKind::UI && !levels.empty())
        {
            // First compile base scripts + each level individually? Actually,
            // check if levels share function names; let's compile base + each level if `--level all`,
            // or if 0-1 levels, just compile directly!
            // Compiling each level takes ~50ms in C++, so 20 levels = ~1s total, 100% accurate!
            sqc::CompileStats agg;
            for (const std::string& lvl : levels)
            {
                sqc::VMCompiler compiler(vm, api);
                std::vector<sqc::Diagnostic> lvlDiags;
                auto st = compiler.CompileProject(platformDir, { lvl }, extraScripts, devMode, lvlDiags);
                agg.filesCompiled = std::max(agg.filesCompiled, st.filesCompiled);
                agg.globalFuncs = st.globalFuncs;
                agg.globalStructs = st.globalStructs;
                agg.globalEnums = st.globalEnums;
                agg.globalConsts = st.globalConsts;
                agg.elapsedMs += st.elapsedMs;

                // Deduplicate diagnostics across repeated base scripts
                for (auto& d : lvlDiags)
                {
                    bool dup = false;
                    for (const auto& ex : allDiagnostics)
                    {
                        if (ex.vm == d.vm && ex.file == d.file && ex.line == d.line && ex.code == d.code && ex.message == d.message)
                        { dup = true; break; }
                    }
                    if (!dup) allDiagnostics.push_back(std::move(d));
                }
            }
            for (const auto& d : allDiagnostics)
            {
                if (d.vm != vm) continue;
                if (d.severity == sqc::Severity::Error) ++agg.errors;
                else if (d.severity == sqc::Severity::Warning) ++agg.warnings;
            }
            vmStats.push_back({ vm, agg });
        }
        else
        {
            sqc::VMCompiler compiler(vm, api);
            auto st = compiler.CompileProject(platformDir, levels, extraScripts, devMode, allDiagnostics);
            vmStats.push_back({ vm, st });
        }
    }

    // Apply --file filters
    std::vector<sqc::Diagnostic> filtered;
    for (const auto& d : allDiagnostics)
    {
        if (fileFilters.empty())
        {
            filtered.push_back(d);
        }
        else
        {
            std::string norm = d.file;
            for (char& c : norm) if (c == '\\') c = '/';
            bool matched = false;
            for (const auto& f : fileFilters)
            {
                std::string nf = f;
                for (char& c : nf) if (c == '\\') c = '/';
                if (norm.find(nf) != std::string::npos) { matched = true; break; }
            }
            if (matched) filtered.push_back(d);
        }
    }

    int totalErrors = 0, totalWarnings = 0;
    for (auto& d : filtered)
    {
        if (strictMode && d.severity == sqc::Severity::Warning)
            d.severity = sqc::Severity::Error;
        if (d.severity == sqc::Severity::Error) ++totalErrors;
        else if (d.severity == sqc::Severity::Warning) ++totalWarnings;
    }

    double totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - totalStart).count();

    if (jsonOut)
    {
        std::cout << "{\n";
        std::cout << "  \"ok\": " << (totalErrors == 0 ? "true" : "false") << ",\n";
        std::cout << "  \"errors\": " << totalErrors << ",\n";
        std::cout << "  \"warnings\": " << totalWarnings << ",\n";
        std::cout << "  \"elapsed_ms\": " << std::fixed << std::setprecision(1) << totalMs << ",\n";
        std::cout << "  \"vms\": [\n";
        for (size_t i = 0; i < vmStats.size(); ++i)
        {
            const auto& [vm, st] = vmStats[i];
            std::cout << "    {\"vm\": \"" << sqc::VMName(vm) << "\", \"files\": " << st.filesCompiled
                      << ", \"global_funcs\": " << st.globalFuncs
                      << ", \"errors\": " << st.errors
                      << ", \"warnings\": " << st.warnings
                      << ", \"elapsed_ms\": " << std::fixed << std::setprecision(1) << st.elapsedMs << "}"
                      << (i + 1 < vmStats.size() ? "," : "") << "\n";
        }
        std::cout << "  ],\n";
        std::cout << "  \"diagnostics\": [\n";
        size_t limit = (maxErrors > 0 && filtered.size() > (size_t)maxErrors) ? (size_t)maxErrors : filtered.size();
        for (size_t i = 0; i < limit; ++i)
        {
            const auto& d = filtered[i];
            std::cout << "    {\"severity\": \"" << sqc::SeverityName(d.severity)
                      << "\", \"code\": \"" << d.code
                      << "\", \"vm\": \"" << sqc::VMName(d.vm)
                      << "\", \"file\": \"" << EscapeJson(d.file)
                      << "\", \"line\": " << d.line
                      << ", \"col\": " << d.col
                      << ", \"message\": \"" << EscapeJson(d.message) << "\"}"
                      << (i + 1 < limit ? "," : "") << "\n";
        }
        std::cout << "  ]\n}\n";
    }
    else
    {
        size_t printed = 0;
        for (const auto& d : filtered)
        {
            if (maxErrors > 0 && (int)printed >= maxErrors)
            {
                std::cout << "... (" << (filtered.size() - printed) << " more diagnostics omitted; use --max-errors 0 to show all)\n";
                break;
            }
            std::cout << "[" << sqc::VMName(d.vm) << "] "
                      << d.file << ":" << d.line << ":" << d.col << ": "
                      << sqc::SeverityName(d.severity) << " " << d.code << ": "
                      << d.message << "\n";
            ++printed;
        }

        if (showStats || totalErrors == 0)
        {
            for (const auto& [vm, st] : vmStats)
            {
                std::cout << "  " << std::left << std::setw(7) << sqc::VMName(vm)
                          << st.filesCompiled << " files, "
                          << st.globalFuncs << " funcs, "
                          << st.globalStructs << " structs, "
                          << st.globalEnums << " enums  ("
                          << std::fixed << std::setprecision(1) << st.elapsedMs << " ms)\n";
            }
        }

        std::cout << (totalErrors == 0 ? "PASS: " : "FAIL: ")
                  << totalErrors << " error(s), " << totalWarnings << " warning(s) in "
                  << std::fixed << std::setprecision(1) << totalMs << " ms\n";
    }

    return (totalErrors == 0) ? 0 : 1;
}
