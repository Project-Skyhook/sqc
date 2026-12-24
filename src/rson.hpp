#pragma once
#include "diagnostic.hpp"
#include <string>
#include <unordered_map>
#include <vector>

namespace sqc
{
    struct RsonEnv
    {
        VMKind vm = VMKind::SERVER;
        bool dev = false;
        bool mp = true;
        bool sp = false;
        bool pc = true;
        bool lobby = false;
        std::string mapName;
        std::string gamemode;
        std::unordered_map<std::string, bool> extraDefines;

        bool EvalIdentifier(const std::string& id) const;
    };

    bool EvalConditionExpr(const std::string& expr, const RsonEnv& env, std::string* errOut = nullptr);

    // Parses a Respawn .rson file (scripts.rson or levels/<map>.rson) and appends active script paths.
    bool ParseRsonScriptList(
        const std::string& rsonPath,
        const RsonEnv& env,
        std::vector<std::string>& outScripts,
        std::vector<Diagnostic>& diagnostics
    );
}
