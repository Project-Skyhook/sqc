#include "api.hpp"
#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace sqc
{
    // Minimal fast recursive JSON DOM for script_api_*.json
    namespace
    {
        struct JVal
        {
            enum Type { Null, Bool, Number, String, Array, Object } type = Null;
            bool b = false;
            double n = 0.0;
            std::string s;
            std::vector<JVal> arr;
            std::unordered_map<std::string, JVal> obj;
        };

        struct JParser
        {
            const std::string& src;
            size_t pos = 0;

            void SkipWS()
            {
                while (pos < src.size() && std::isspace((unsigned char)src[pos])) ++pos;
            }

            std::string ParseString()
            {
                SkipWS();
                if (pos >= src.size() || src[pos] != '"') return {};
                ++pos;
                std::string out;
                while (pos < src.size() && src[pos] != '"')
                {
                    if (src[pos] == '\\' && pos + 1 < src.size())
                    {
                        ++pos;
                        char esc = src[pos++];
                        switch (esc)
                        {
                        case '"': out.push_back('"'); break;
                        case '\\': out.push_back('\\'); break;
                        case '/': out.push_back('/'); break;
                        case 'b': out.push_back('\b'); break;
                        case 'f': out.push_back('\f'); break;
                        case 'n': out.push_back('\n'); break;
                        case 'r': out.push_back('\r'); break;
                        case 't': out.push_back('\t'); break;
                        case 'u':
                            if (pos + 4 <= src.size()) pos += 4;
                            out.push_back('?');
                            break;
                        default: out.push_back(esc); break;
                        }
                    }
                    else
                    {
                        out.push_back(src[pos++]);
                    }
                }
                if (pos < src.size() && src[pos] == '"') ++pos;
                return out;
            }

            JVal ParseValue()
            {
                SkipWS();
                JVal v;
                if (pos >= src.size()) return v;
                char c = src[pos];
                if (c == '"')
                {
                    v.type = JVal::String;
                    v.s = ParseString();
                }
                else if (c == '{')
                {
                    v.type = JVal::Object;
                    ++pos;
                    SkipWS();
                    if (pos < src.size() && src[pos] == '}') { ++pos; return v; }
                    while (pos < src.size())
                    {
                        SkipWS();
                        std::string k = ParseString();
                        SkipWS();
                        if (pos < src.size() && src[pos] == ':') ++pos;
                        v.obj.emplace(std::move(k), ParseValue());
                        SkipWS();
                        if (pos < src.size() && src[pos] == ',') { ++pos; continue; }
                        if (pos < src.size() && src[pos] == '}') { ++pos; break; }
                        break;
                    }
                }
                else if (c == '[')
                {
                    v.type = JVal::Array;
                    ++pos;
                    SkipWS();
                    if (pos < src.size() && src[pos] == ']') { ++pos; return v; }
                    while (pos < src.size())
                    {
                        v.arr.push_back(ParseValue());
                        SkipWS();
                        if (pos < src.size() && src[pos] == ',') { ++pos; continue; }
                        if (pos < src.size() && src[pos] == ']') { ++pos; break; }
                        break;
                    }
                }
                else if (c == 't' && src.compare(pos, 4, "true") == 0)
                {
                    v.type = JVal::Bool; v.b = true; pos += 4;
                }
                else if (c == 'f' && src.compare(pos, 5, "false") == 0)
                {
                    v.type = JVal::Bool; v.b = false; pos += 5;
                }
                else if (c == 'n' && src.compare(pos, 4, "null") == 0)
                {
                    v.type = JVal::Null; pos += 4;
                }
                else
                {
                    v.type = JVal::Number;
                    size_t start = pos;
                    while (pos < src.size() && (std::isdigit((unsigned char)src[pos]) || src[pos] == '-' || src[pos] == '+' || src[pos] == '.' || src[pos] == 'e' || src[pos] == 'E'))
                        ++pos;
                    try { v.n = std::stod(src.substr(start, pos - start)); } catch (...) { v.n = 0.0; }
                }
                return v;
            }
        };

        std::string Trim(const std::string& s)
        {
            size_t a = 0;
            while (a < s.size() && std::isspace((unsigned char)s[a])) ++a;
            size_t b = s.size();
            while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
            return s.substr(a, b - a);
        }

        void ExtractTypeNames(const std::string& typeStr, std::unordered_set<std::string>& outTypes)
        {
            size_t i = 0;
            while (i < typeStr.size())
            {
                if (std::isalpha((unsigned char)typeStr[i]) || typeStr[i] == '_')
                {
                    size_t start = i;
                    while (i < typeStr.size() && (std::isalnum((unsigned char)typeStr[i]) || typeStr[i] == '_')) ++i;
                    std::string tok = typeStr.substr(start, i - start);
                    // Heuristic: native struct types start with uppercase (TraceResults, VisibleEntityInCone, etc.)
                    if (!tok.empty() && std::isupper((unsigned char)tok[0]))
                        outTypes.insert(tok);
                }
                else
                {
                    ++i;
                }
            }
        }
    }

    void ParseParamStringArity(const std::string& params, bool variadicHint, int& minArgs, int& maxArgs, bool& variadic)
    {
        minArgs = 0;
        maxArgs = 0;
        variadic = variadicHint;

        std::string trimmed = Trim(params);
        if (trimmed.size() >= 2 && trimmed.front() == '(' && trimmed.back() == ')')
            trimmed = Trim(trimmed.substr(1, trimmed.size() - 2));
        if (trimmed.empty() || trimmed == "void")
        {
            if (variadic) maxArgs = INT_MAX;
            return;
        }

        // Split top-level commas respecting <...>, (...), [...]
        std::vector<std::string> parts;
        int angle = 0, paren = 0, bracket = 0;
        bool inStr = false;
        size_t start = 0;
        for (size_t i = 0; i < trimmed.size(); ++i)
        {
            char c = trimmed[i];
            if (inStr)
            {
                if (c == '\\' && i + 1 < trimmed.size()) ++i;
                else if (c == '"') inStr = false;
                continue;
            }
            if (c == '"') { inStr = true; continue; }
            if (c == '<') ++angle;
            else if (c == '>' && angle > 0) --angle;
            else if (c == '(') ++paren;
            else if (c == ')' && paren > 0) --paren;
            else if (c == '[') ++bracket;
            else if (c == ']' && bracket > 0) --bracket;
            else if (c == ',' && angle == 0 && paren == 0 && bracket == 0)
            {
                parts.push_back(Trim(trimmed.substr(start, i - start)));
                start = i + 1;
            }
        }
        if (start < trimmed.size())
            parts.push_back(Trim(trimmed.substr(start)));

        for (const std::string& part : parts)
        {
            if (part.empty()) continue;
            if (part == "..." || part.find("...") != std::string::npos)
            {
                variadic = true;
                maxArgs = INT_MAX;
                continue;
            }
            bool isOptional = false;
            if (!part.empty() && part.front() == '[')
                isOptional = true;
            // Check for '=' at top level (default argument)
            int a = 0, p = 0;
            for (char c : part)
            {
                if (c == '<') ++a;
                else if (c == '>' && a > 0) --a;
                else if (c == '(') ++p;
                else if (c == ')' && p > 0) --p;
                else if (c == '=' && a == 0 && p == 0) { isOptional = true; break; }
            }

            if (!isOptional)
                ++minArgs;
            if (!variadic)
                ++maxArgs;
        }

        if (variadic)
            maxArgs = INT_MAX;
    }

    bool NativeAPI::LoadFromJson(const std::string& jsonPath, std::string* errOut)
    {
        std::ifstream ifs(jsonPath, std::ios::binary);
        if (!ifs.is_open())
        {
            if (errOut) *errOut = "Cannot open native API file: " + jsonPath;
            return false;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        std::string text = ss.str();

        JParser parser{ text, 0 };
        JVal root = parser.ParseValue();
        if (root.type != JVal::Object)
        {
            if (errOut) *errOut = "Malformed JSON in: " + jsonPath;
            return false;
        }

        // Functions
        auto fnIt = root.obj.find("functions");
        if (fnIt != root.obj.end() && fnIt->second.type == JVal::Object)
        {
            for (const auto& [name, val] : fnIt->second.obj)
            {
                if (val.type != JVal::Object) continue;
                FuncSig sig;
                sig.name = name;
                sig.isNative = true;
                if (auto it = val.obj.find("return"); it != val.obj.end())
                {
                    sig.returnType = it->second.s;
                    ExtractTypeNames(sig.returnType, nativeTypes);
                }
                if (auto it = val.obj.find("params"); it != val.obj.end())
                {
                    sig.rawParams = it->second.s;
                    ExtractTypeNames(sig.rawParams, nativeTypes);
                }
                bool varHint = false;
                if (auto it = val.obj.find("variadic"); it != val.obj.end()) varHint = it->second.b;
                ParseParamStringArity(sig.rawParams, varHint, sig.minArgs, sig.maxArgs, sig.variadic);

                // Respawn VGUI Hud_* native bindings often omit the leading `var element` parameter
                // in their help string or parse variable stack args dynamically (e.g. Hud_SetColor).
                if (name.rfind("Hud_", 0) == 0)
                {
                    if (sig.rawParams.empty())
                    {
                        sig.unknownArity = true;
                    }
                    else if (sig.rawParams.find("var ") == std::string::npos && sig.rawParams.find("element") == std::string::npos)
                    {
                        sig.maxArgs = sig.variadic ? INT_MAX : (sig.maxArgs + 1);
                    }
                }
                // Untyped help-string-only bindings (no space between type & param name, e.g. `player, text, xPos`)
                // frequently allow optional trailing parameters via sq_gettop.
                if (!sig.rawParams.empty() && sig.rawParams.find(' ') == std::string::npos && sig.rawParams.find(',') != std::string::npos)
                {
                    sig.unknownArity = true;
                }
                if (name == "SendHudMessage" || name == "Rumble_Play")
                {
                    sig.unknownArity = true;
                }

                functions[name] = std::move(sig);
            }
        }

        // Classes
        auto clsIt = root.obj.find("classes");
        if (clsIt != root.obj.end() && clsIt->second.type == JVal::Object)
        {
            for (const auto& [cname, cval] : clsIt->second.obj)
            {
                if (cval.type != JVal::Object) continue;
                ClassInfo ci;
                ci.name = cname;
                if (auto it = cval.obj.find("base"); it != cval.obj.end()) ci.baseName = it->second.s;
                if (auto mit = cval.obj.find("methods"); mit != cval.obj.end() && mit->second.type == JVal::Object)
                {
                    for (const auto& [mname, mval] : mit->second.obj)
                    {
                        if (mval.type != JVal::Object) continue;
                        FuncSig msig;
                        msig.name = mname;
                        msig.isNative = true;
                        if (auto it = mval.obj.find("return"); it != mval.obj.end())
                        {
                            msig.returnType = it->second.s;
                            ExtractTypeNames(msig.returnType, nativeTypes);
                        }
                        if (auto it = mval.obj.find("params"); it != mval.obj.end())
                        {
                            msig.rawParams = it->second.s;
                            ExtractTypeNames(msig.rawParams, nativeTypes);
                        }
                        bool varHint = false;
                        if (auto it = mval.obj.find("variadic"); it != mval.obj.end()) varHint = it->second.b;
                        ParseParamStringArity(msig.rawParams, varHint, msig.minArgs, msig.maxArgs, msig.variadic);
                        ci.methods[mname] = std::move(msig);
                    }
                }
                classes[cname] = std::move(ci);
            }
        }

        // Root globals
        auto rgIt = root.obj.find("root_globals");
        if (rgIt != root.obj.end() && rgIt->second.type == JVal::Object)
        {
            for (const auto& [gname, gval] : rgIt->second.obj)
            {
                rootGlobals[gname] = gval.s;
                if (gval.s == "nativeclosure" || gval.s == "closure")
                {
                    if (functions.find(gname) == functions.end())
                    {
                        FuncSig sig;
                        sig.name = gname;
                        sig.returnType = "var";
                        sig.variadic = true;
                        sig.unknownArity = true;
                        sig.maxArgs = INT_MAX;
                        sig.isNative = true;
                        functions[gname] = std::move(sig);
                    }
                }
            }
        }

        // Constants
        auto cIt = root.obj.find("constants");
        if (cIt != root.obj.end() && cIt->second.type == JVal::Object)
        {
            for (const auto& [cname, cval] : cIt->second.obj)
            {
                std::string t = "int";
                if (cval.type == JVal::Bool) t = "bool";
                else if (cval.type == JVal::String) t = "string";
                else if (cval.type == JVal::Number) t = "number";
                constants[cname] = t;
            }
        }

        // Enums
        auto eIt = root.obj.find("enums");
        if (eIt != root.obj.end() && eIt->second.type == JVal::Object)
        {
            for (const auto& [ename, eval] : eIt->second.obj)
            {
                if (eval.type != JVal::Object) continue;
                auto& members = enums[ename];
                for (const auto& [mname, _] : eval.obj)
                    members.insert(mname);
            }
        }

        RegisterStdlib();
        RebuildEntityMethodIndex();
        return true;
    }

    void NativeAPI::RegisterStdlib()
    {
        auto addStdFunc = [&](const char* name, const char* ret, int minA, int maxA, bool var = false)
        {
            if (functions.find(name) == functions.end())
            {
                FuncSig s;
                s.name = name;
                s.returnType = ret;
                s.minArgs = minA;
                s.maxArgs = var ? INT_MAX : maxA;
                s.variadic = var;
                s.isNative = true;
                functions[name] = std::move(s);
            }
        };

        // Squirrel stdlib math & string & base functions (not in RegisterFunctionGuts)
        addStdFunc("abs", "int", 1, 1);
        addStdFunc("fabs", "float", 1, 1);
        addStdFunc("sqrt", "float", 1, 1);
        addStdFunc("sin", "float", 1, 1);
        addStdFunc("cos", "float", 1, 1);
        addStdFunc("tan", "float", 1, 1);
        addStdFunc("asin", "float", 1, 1);
        addStdFunc("acos", "float", 1, 1);
        addStdFunc("atan", "float", 1, 1);
        addStdFunc("atan2", "float", 2, 2);
        addStdFunc("floor", "float", 1, 1);
        addStdFunc("ceil", "float", 1, 1);
        addStdFunc("pow", "float", 2, 2);
        addStdFunc("exp", "float", 1, 1);
        addStdFunc("log", "float", 1, 1);
        addStdFunc("log10", "float", 1, 1);
        addStdFunc("rand", "int", 0, 0);
        addStdFunc("srand", "void", 1, 1);
        addStdFunc("min", "float", 2, 2);
        addStdFunc("max", "float", 2, 2);
        addStdFunc("minint", "int", 2, 2);
        addStdFunc("maxint", "int", 2, 2);
        addStdFunc("clamp", "float", 3, 3);
        addStdFunc("format", "string", 1, INT_MAX, true);
        addStdFunc("strip", "string", 1, 1);
        addStdFunc("lstrip", "string", 1, 1);
        addStdFunc("rstrip", "string", 1, 1);
        addStdFunc("split", "array<string>", 2, 2);
        addStdFunc("regexp", "var", 1, 1);
        addStdFunc("Assert", "void", 1, INT_MAX, true);
        addStdFunc("assert", "void", 1, INT_MAX, true);
        addStdFunc("Vector", "vector", 0, 3);
        addStdFunc("print", "void", 0, INT_MAX, true);
        addStdFunc("printf", "void", 1, INT_MAX, true);
        addStdFunc("printl", "void", 0, INT_MAX, true);
        addStdFunc("printt", "void", 0, INT_MAX, true);
        addStdFunc("Warning", "void", 0, INT_MAX, true);
        addStdFunc("IsValid", "bool", 1, 1);
        addStdFunc("type", "string", 1, 1);
        addStdFunc("array", "array", 1, 2);
        addStdFunc("arrayofsize", "array", 1, 2);
        addStdFunc("GetFunctionSignature", "string", 1, 1);
        addStdFunc("AnglesToForward", "vector", 1, 1);
        addStdFunc("AnglesToRight", "vector", 1, 1);
        addStdFunc("AnglesToUp", "vector", 1, 1);
        addStdFunc("AnglesCompose", "vector", 2, 2);
        addStdFunc("AnglesInverse", "vector", 1, 1);
        addStdFunc("AnglesLerp", "vector", 3, 3);
        addStdFunc("VectorToAngles", "vector", 1, 1);
        addStdFunc("VectorRotate", "vector", 2, 2);
        addStdFunc("Length", "float", 1, 1);
        addStdFunc("LengthSqr", "float", 1, 1);
        addStdFunc("Length2D", "float", 1, 1);
        addStdFunc("Length2DSqr", "float", 1, 1);
        addStdFunc("DotProduct", "float", 2, 2);
        addStdFunc("DotProduct2D", "float", 2, 2);
        addStdFunc("CrossProduct", "vector", 2, 2);
        addStdFunc("Normalize", "vector", 1, 1);
        addStdFunc("Distance", "float", 2, 2);
        addStdFunc("DistanceSqr", "float", 2, 2);
        addStdFunc("Distance2D", "float", 2, 2);
        addStdFunc("Distance2DSqr", "float", 2, 2);
        addStdFunc("Obfuscate", "var", 1, 2);
        addStdFunc("RegisterSignal", "void", 1, 1);
        addStdFunc("IsValidSignal", "bool", 1, 1);
        addStdFunc("Wait", "void", 1, 1);
        addStdFunc("WaitSignal", "table", 2, INT_MAX, true);
        addStdFunc("WaitSignalTimeout", "table", 3, INT_MAX, true);
        addStdFunc("WaitSignalForever", "table", 2, INT_MAX, true);
        addStdFunc("signum", "float", 1, 1);
        addStdFunc("deg_sin", "float", 1, 1);
        addStdFunc("deg_cos", "float", 1, 1);
        addStdFunc("deg_tan", "float", 1, 1);
        addStdFunc("deg_asin", "float", 1, 1);
        addStdFunc("deg_acos", "float", 1, 1);
        addStdFunc("deg_atan", "float", 1, 1);
        addStdFunc("deg_atan2", "float", 2, 2);
        addStdFunc("Signal", "void", 2, INT_MAX, true);
        addStdFunc("EndSignal", "void", 2, INT_MAX, true);
        addStdFunc("OnThreadEnd", "void", 1, 1);
        addStdFunc("WaitFrame", "void", 0, 0);
        addStdFunc("WaitForever", "void", 0, 0);
        addStdFunc("WaitEndFrame", "void", 0, 0);
        addStdFunc("GetStack", "string", 0, 1);
        addStdFunc("DumpStack", "void", 0, 1);
        addStdFunc("ThreadHasSignal", "bool", 2, 2);
        addStdFunc("SetThreadName", "void", 1, 1);
        addStdFunc("IsNewThread", "bool", 0, 0);
        addStdFunc("AssertIsNewThread", "void", 0, 0);
        addStdFunc("AssertNotNewThread", "void", 0, 0);

        // Built-in constants / implicit keywords
        const char* stdConsts[] = {
            "PI", "RAND_MAX", "INT_MAX", "INT_MIN", "FLT_MAX", "FLT_MIN", "FLT_EPSILON",
            "SERVER", "CLIENT", "UI", "MP", "SP", "DEV", "DEVELOPER", "LISTEN_SERVER",
            "PC_PROG", "CONSOLE_PROG", "DURANGO_PROG", "PS4_PROG", "LOBBY",
            "_version_", "_intsize_", "_floatsize_", "_charsize_",
            "this", "base", "vargv", "vargc"
        };
        for (const char* c : stdConsts)
        {
            if (constants.find(c) == constants.end())
                constants[c] = "var";
        }

        // Common native C++ structs passed/returned by engine APIs
        const char* extraNativeTypes[] = {
            "TraceResults", "VisibleEntityInCone", "GRXUserInfo", "GRXScriptOffer",
            "Party", "PartyMember", "PartyMemberInfo", "CommunityUserInfo",
            "SettingsAssetGUID", "WeaponPrimaryAttackParams", "ScriptDamageInfo",
            "UISize", "UIPos", "ClientHudMessage", "MatchmakingData"
        };
        for (const char* nt : extraNativeTypes)
            nativeTypes.insert(nt);

        // Built-in type delegates
        builtinMethods["array"] = {
            "len", "append", "push", "extend", "pop", "top", "insert", "remove", "fastremove",
            "removebyvalue", "fastremovebyvalue", "resize", "reverse", "sort", "slice", "find",
            "contains", "clear", "apply", "map", "reduce", "filter", "randomize", "getrandom",
            "clone", "weakref", "tostring", "isEmpty"
        };
        builtinMethods["string"] = {
            "len", "tointeger", "tofloat", "tostring", "slice", "find", "tolower", "toupper",
            "split", "strip", "lstrip", "rstrip", "weakref"
        };
        builtinMethods["table"] = {
            "len", "rawget", "rawset", "rawdelete", "rawin", "clear", "setdelegate", "getdelegate",
            "filter", "keys", "values", "weakref", "tostring"
        };
        builtinMethods["vector"] = {
            "Length", "LengthSqr", "Length2D", "Length2DSqr", "Norm", "Dot", "Cross", "tostring"
        };
        builtinMethods["number"] = {
            "tofloat", "tointeger", "tostring", "tochar", "weakref"
        };
        builtinMethods["closure"] = {
            "call", "pcall", "acall", "pacall", "bindenv", "getinfos", "setroot", "getroot", "weakref"
        };
        builtinMethods["thread"] = {
            "call", "wakeup", "getstatus", "getstackinfos", "weakref"
        };
        builtinMethods["weakref"] = {
            "ref", "weakref"
        };
    }

    void NativeAPI::RebuildEntityMethodIndex()
    {
        allEntityMethods.clear();
        for (const auto& [cname, ci] : classes)
        {
            for (const auto& [mname, msig] : ci.methods)
            {
                allEntityMethods[mname].push_back(&msig);
            }
        }
    }

    const FuncSig* NativeAPI::FindClassMethod(const std::string& className, const std::string& methodName) const
    {
        std::string cur = className;
        int guard = 0;
        while (!cur.empty() && guard++ < 16)
        {
            auto cit = classes.find(cur);
            if (cit == classes.end()) break;
            auto mit = cit->second.methods.find(methodName);
            if (mit != cit->second.methods.end())
                return &mit->second;
            cur = cit->second.baseName;
        }
        return nullptr;
    }

    bool NativeAPI::HasAnyEntityMethod(const std::string& methodName) const
    {
        return allEntityMethods.find(methodName) != allEntityMethods.end();
    }
}
