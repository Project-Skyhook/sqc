#include "api.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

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
            bool isFloat = false;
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
                    {
                        if (src[pos] == '.' || src[pos] == 'e' || src[pos] == 'E') v.isFloat = true;
                        ++pos;
                    }
                    try { v.n = std::stod(src.substr(start, pos - start)); } catch (...) { v.n = 0.0; }
                }
                return v;
            }
        };

        std::string Trim(const std::string& s)
        {
            return TypeRef::TrimStr(s);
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
                    if (!tok.empty() && std::isupper((unsigned char)tok[0]))
                        outTypes.insert(tok);
                }
                else
                {
                    ++i;
                }
            }
        }

        bool IsLikelyTypeKeyword(const std::string& tok)
        {
            static const std::unordered_set<std::string> kKnown = {
                "void", "int", "float", "bool", "string", "vector", "asset",
                "entity", "var", "table", "array", "Obfuscate", "structdef",
                "functionref", "thread", "userdata", "number", "integer", "boolean", "closure"
            };
            if (kKnown.count(tok)) return true;
            if (!tok.empty() && std::isupper((unsigned char)tok[0])) return true;
            return false;
        }

        bool VMMatchesString(VMKind vm, const std::string& vmStr)
        {
            if (vmStr.empty() || vmStr == "all" || vmStr == "shared") return true;
            if (vm == VMKind::SERVER && (vmStr == "server" || vmStr == "SERVER")) return true;
            if (vm == VMKind::CLIENT && (vmStr == "client" || vmStr == "CLIENT")) return true;
            if (vm == VMKind::UI && (vmStr == "ui" || vmStr == "UI")) return true;
            return false;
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

        auto parts = TypeRef::SplitTopLevel(trimmed, ',');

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

    void ParseNativeParamTypes(const std::string& params, std::vector<ParamInfo>& outParams)
    {
        outParams.clear();
        std::string trimmed = Trim(params);
        if (trimmed.size() >= 2 && trimmed.front() == '(' && trimmed.back() == ')')
            trimmed = Trim(trimmed.substr(1, trimmed.size() - 2));
        if (trimmed.empty() || trimmed == "void")
            return;

        auto parts = TypeRef::SplitTopLevel(trimmed, ',');
        for (std::string part : parts)
        {
            part = Trim(part);
            if (part.empty() || part == "..." || part.find("...") != std::string::npos)
                continue;

            bool hasDefault = false;
            if (!part.empty() && part.front() == '[')
            {
                hasDefault = true;
                part.erase(part.begin());
                if (!part.empty() && part.back() == ']') part.pop_back();
                part = Trim(part);
            }

            // Strip `= default` at top level
            {
                int a = 0, p = 0, b = 0;
                for (size_t i = 0; i < part.size(); ++i)
                {
                    char c = part[i];
                    if (c == '<') ++a;
                    else if (c == '>' && a > 0) --a;
                    else if (c == '(') ++p;
                    else if (c == ')' && p > 0) --p;
                    else if (c == '[') ++b;
                    else if (c == ']' && b > 0) --b;
                    else if (c == '=' && a == 0 && p == 0 && b == 0)
                    {
                        hasDefault = true;
                        part = Trim(part.substr(0, i));
                        break;
                    }
                }
            }

            if (part.empty()) continue;

            // Split `<Type> <paramName>` by finding the last top-level whitespace not inside `<...>` or `(...)`
            // Watch out for trailing ` ornull` (which is part of the type, NOT a param name!)
            int a = 0, p = 0;
            size_t lastSpace = std::string::npos;
            for (size_t i = 0; i < part.size(); ++i)
            {
                char c = part[i];
                if (c == '<') ++a;
                else if (c == '>' && a > 0) --a;
                else if (c == '(') ++p;
                else if (c == ')' && p > 0) --p;
                else if (std::isspace((unsigned char)c) && a == 0 && p == 0)
                    lastSpace = i;
            }

            ParamInfo info;
            info.hasDefault = hasDefault;

            if (lastSpace != std::string::npos)
            {
                std::string tail = Trim(part.substr(lastSpace + 1));
                std::string head = Trim(part.substr(0, lastSpace));
                if (tail == "ornull" || tail.find('(') != std::string::npos || tail.find('>') != std::string::npos || tail.find("functionref") != std::string::npos)
                {
                    // Whole string is a type with no parameter name
                    info.type = TypeRef::Parse(part);
                }
                else
                {
                    info.name = tail;
                    info.type = TypeRef::Parse(head);
                }
            }
            else
            {
                // Single token: either a bare type (`float`) or an untyped param name (`player`)
                if (IsLikelyTypeKeyword(part) || part.find('<') != std::string::npos)
                    info.type = TypeRef::Parse(part);
                else
                {
                    info.name = part;
                    info.type = TypeRef::Var();
                }
            }

            outParams.push_back(std::move(info));
        }
    }

    bool NativeAPI::MergeFromJson(const std::string& jsonPath, std::string* errOut)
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

        // Optional VM filter in overlay files (e.g. "vm": "server" | "client" | "ui" | "all")
        if (auto vmIt = root.obj.find("vm"); vmIt != root.obj.end() && vmIt->second.type == JVal::String)
        {
            if (!VMMatchesString(vm, vmIt->second.s))
                return true; // Not applicable to this VM
        }

        // Functions
        auto fnIt = root.obj.find("functions");
        if (fnIt != root.obj.end() && fnIt->second.type == JVal::Object)
        {
            for (const auto& [name, val] : fnIt->second.obj)
            {
                if (val.type != JVal::Object) continue;
                if (auto fvm = val.obj.find("vm"); fvm != val.obj.end() && fvm->second.type == JVal::String)
                {
                    if (!VMMatchesString(vm, fvm->second.s)) continue;
                }
                FuncSig sig;
                sig.name = name;
                sig.isNative = true;
                if (auto it = val.obj.find("return"); it != val.obj.end())
                {
                    sig.returnType = it->second.s;
                    sig.parsedReturnType = TypeRef::Parse(sig.returnType);
                    ExtractTypeNames(sig.returnType, nativeTypes);
                }
                else
                {
                    sig.returnType = "var";
                    sig.parsedReturnType = TypeRef::Var();
                }
                if (auto it = val.obj.find("params"); it != val.obj.end())
                {
                    sig.rawParams = it->second.s;
                    ExtractTypeNames(sig.rawParams, nativeTypes);
                }
                bool varHint = false;
                if (auto it = val.obj.find("variadic"); it != val.obj.end()) varHint = it->second.b;
                ParseParamStringArity(sig.rawParams, varHint, sig.minArgs, sig.maxArgs, sig.variadic);
                ParseNativeParamTypes(sig.rawParams, sig.params);

                // Respawn VGUI Hud_* native bindings often omit the leading `var element` parameter
                // in their help string or parse variable stack args dynamically (e.g. Hud_SetColor).
                if (name.rfind("Hud_", 0) == 0)
                {
                    sig.skipParamTypes = true;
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
                if (!sig.rawParams.empty() && sig.rawParams.find(' ') == std::string::npos && sig.rawParams.find(',') != std::string::npos)
                {
                    sig.unknownArity = true;
                    sig.skipParamTypes = true;
                }
                if (name == "SendHudMessage" || name == "Rumble_Play" || name == "RuiSetArg" ||
                    name.rfind("RuiSet", 0) == 0 || name.rfind("RuiTrack", 0) == 0)
                {
                    sig.skipParamTypes = true;
                }
                if (name == "SendHudMessage" || name == "Rumble_Play")
                {
                    sig.unknownArity = true;
                }
                if (name == "CreatePlayerPOI")
                {
                    sig.returnType = "entity";
                    sig.parsedReturnType = TypeRef::Simple("entity");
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
                ClassInfo& ci = classes[cname];
                ci.name = cname;
                if (auto it = cval.obj.find("base"); it != cval.obj.end() && !it->second.s.empty())
                    ci.baseName = it->second.s;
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
                            msig.parsedReturnType = TypeRef::Parse(msig.returnType);
                            ExtractTypeNames(msig.returnType, nativeTypes);
                        }
                        else
                        {
                            msig.returnType = "var";
                            msig.parsedReturnType = TypeRef::Var();
                        }
                        if (auto it = mval.obj.find("params"); it != mval.obj.end())
                        {
                            msig.rawParams = it->second.s;
                            ExtractTypeNames(msig.rawParams, nativeTypes);
                        }
                        bool varHint = false;
                        if (auto it = mval.obj.find("variadic"); it != mval.obj.end()) varHint = it->second.b;
                        ParseParamStringArity(msig.rawParams, varHint, msig.minArgs, msig.maxArgs, msig.variadic);
                        ParseNativeParamTypes(msig.rawParams, msig.params);
                        ci.methods[mname] = std::move(msig);
                    }
                }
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
                        sig.parsedReturnType = TypeRef::Var();
                        sig.variadic = true;
                        sig.unknownArity = true;
                        sig.skipParamTypes = true;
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
                else if (cval.type == JVal::Number) t = cval.isFloat ? "float" : "int";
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

        RebuildEntityMethodIndex();
        return true;
    }

    bool NativeAPI::LoadFromJson(const std::string& jsonPath, std::string* errOut)
    {
        if (!MergeFromJson(jsonPath, errOut))
            return false;
        RegisterStdlib();
        RebuildEntityMethodIndex();
        return true;
    }

    // Automatically scan C++ SDK sources for DEFINE_*_SCRIPTFUNC_NAMED(...) registrations
    int NativeAPI::LoadFromSdkSourceDir(const std::string& sdkSrcDir)
    {
        if (sdkSrcDir.empty() || !fs::exists(sdkSrcDir)) return 0;
        int added = 0;

        auto parseCppString = [](const std::string& s, size_t& i) -> std::string
        {
            while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
            if (i >= s.size() || s[i] != '"') return {};
            std::string out;
            while (i < s.size() && s[i] == '"')
            {
                ++i;
                while (i < s.size() && s[i] != '"')
                {
                    if (s[i] == '\\' && i + 1 < s.size()) { ++i; out.push_back(s[i++]); }
                    else out.push_back(s[i++]);
                }
                if (i < s.size() && s[i] == '"') ++i;
                while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
            }
            return out;
        };

        auto parseCppArg = [&](const std::string& s, size_t& i) -> std::string
        {
            while (i < s.size() && (std::isspace((unsigned char)s[i]) || s[i] == ',')) ++i;
            if (i < s.size() && s[i] == '"') return parseCppString(s, i);
            size_t start = i;
            int depth = 0;
            while (i < s.size())
            {
                char c = s[i];
                if (c == '(') ++depth;
                else if (c == ')') { if (depth == 0) break; --depth; }
                else if (c == ',' && depth == 0) break;
                else if (c == '/' && i + 1 < s.size() && s[i + 1] == '/')
                {
                    while (i < s.size() && s[i] != '\n') ++i;
                    continue;
                }
                ++i;
            }
            return Trim(s.substr(start, i - start));
        };

        std::error_code ec;
        for (const auto& entry : fs::recursive_directory_iterator(sdkSrcDir, ec))
        {
            if (!entry.is_regular_file()) continue;
            auto ext = entry.path().extension().string();
            if (ext != ".cpp" && ext != ".h") continue;
            std::string pathStr = entry.path().generic_string();
            if (pathStr.find("/thirdparty/") != std::string::npos ||
                pathStr.find("/pluginsdk/") != std::string::npos)
                continue;

            std::ifstream ifs(entry.path(), std::ios::binary);
            if (!ifs.is_open()) continue;
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string text = ss.str();
            if (text.find("SCRIPTFUNC_NAMED") == std::string::npos) continue;

            size_t pos = 0;
            while ((pos = text.find("DEFINE_", pos)) != std::string::npos)
            {
                size_t lp = text.find('(', pos);
                if (lp == std::string::npos || lp - pos > 64) { pos += 7; continue; }
                std::string macro = text.substr(pos, lp - pos);
                pos = lp + 1;

                if (macro.find("SCRIPTFUNC_NAMED") == std::string::npos) continue;

                // Match VM applicability
                bool applies = false;
                if (macro.find("_SHARED_") != std::string::npos) applies = true;
                else if (macro.find("_SERVER_") != std::string::npos) applies = (vm == VMKind::SERVER);
                else if (macro.find("_CLIENT_") != std::string::npos) applies = (vm == VMKind::CLIENT);
                else if (macro.find("_UISERVER_") != std::string::npos || macro.find("_ADMIN_") != std::string::npos || macro.find("_UI_") != std::string::npos)
                    applies = (vm == VMKind::UI);

                if (!applies) continue;

                // Macro formats:
                // DEFINE_*_SCRIPTFUNC_NAMED(s, funcName, help, retType, params, isVariadic)
                // DEFINE_*_SCRIPTFUNC_NAMED_CUSTOM(s, scriptName, cppFunc, help, retType, params, isVariadic)
                size_t idx = lp + 1;
                std::string argVm = parseCppArg(text, idx);
                (void)argVm;
                std::string nameArg = parseCppArg(text, idx);
                if (macro.find("_CUSTOM") != std::string::npos)
                {
                    (void)parseCppArg(text, idx); // cppFunc
                }
                std::string helpArg = parseCppArg(text, idx);
                (void)helpArg;
                std::string retArg = parseCppArg(text, idx);
                std::string paramsArg = parseCppArg(text, idx);
                std::string varArg = parseCppArg(text, idx);

                // Clean quotes if scriptName was string literal
                if (nameArg.size() >= 2 && nameArg.front() == '"' && nameArg.back() == '"')
                    nameArg = nameArg.substr(1, nameArg.size() - 2);
                if (nameArg.empty() || !std::isalpha((unsigned char)nameArg[0])) continue;

                FuncSig sig;
                sig.name = nameArg;
                sig.isNative = true;
                sig.returnType = retArg.empty() ? "var" : retArg;
                sig.parsedReturnType = TypeRef::Parse(sig.returnType);
                sig.rawParams = paramsArg;
                bool varHint = (varArg == "true" || varArg == "1");
                ParseParamStringArity(sig.rawParams, varHint, sig.minArgs, sig.maxArgs, sig.variadic);
                ParseNativeParamTypes(sig.rawParams, sig.params);
                ExtractTypeNames(sig.returnType, nativeTypes);
                ExtractTypeNames(sig.rawParams, nativeTypes);

                if (functions.find(nameArg) == functions.end())
                    ++added;
                functions[nameArg] = std::move(sig);
            }
        }
        return added;
    }

    void NativeAPI::RegisterStdlib()
    {
        auto addStdFunc = [&](const char* name, const char* ret, const char* paramStr, int minA, int maxA, bool var = false)
        {
            if (functions.find(name) == functions.end())
            {
                FuncSig s;
                s.name = name;
                s.returnType = ret;
                s.parsedReturnType = TypeRef::Parse(ret);
                s.rawParams = paramStr ? paramStr : "";
                if (!s.rawParams.empty())
                    ParseNativeParamTypes(s.rawParams, s.params);
                s.minArgs = minA;
                s.maxArgs = var ? INT_MAX : maxA;
                s.variadic = var;
                s.isNative = true;
                functions[name] = std::move(s);
            }
        };

        // Squirrel stdlib math & string & base functions (not in RegisterFunctionGuts)
        addStdFunc("abs", "int", "int x", 1, 1);
        addStdFunc("fabs", "float", "float x", 1, 1);
        addStdFunc("sqrt", "float", "float x", 1, 1);
        addStdFunc("sin", "float", "float x", 1, 1);
        addStdFunc("cos", "float", "float x", 1, 1);
        addStdFunc("tan", "float", "float x", 1, 1);
        addStdFunc("asin", "float", "float x", 1, 1);
        addStdFunc("acos", "float", "float x", 1, 1);
        addStdFunc("atan", "float", "float x", 1, 1);
        addStdFunc("atan2", "float", "float y, float x", 2, 2);
        addStdFunc("floor", "float", "float x", 1, 1);
        addStdFunc("ceil", "float", "float x", 1, 1);
        addStdFunc("pow", "float", "float x, float y", 2, 2);
        addStdFunc("exp", "float", "float x", 1, 1);
        addStdFunc("log", "float", "float x", 1, 1);
        addStdFunc("log10", "float", "float x", 1, 1);
        addStdFunc("rand", "int", "", 0, 0);
        addStdFunc("srand", "void", "int seed", 1, 1);
        addStdFunc("min", "float", "float a, float b", 2, 2);
        addStdFunc("max", "float", "float a, float b", 2, 2);
        addStdFunc("minint", "int", "int a, int b", 2, 2);
        addStdFunc("maxint", "int", "int a, int b", 2, 2);
        addStdFunc("modint", "int", "int a, int b", 2, 2);
        addStdFunc("clamp", "float", "float val, float lo, float hi", 3, 3);
        addStdFunc("format", "string", "string fmt, ...", 1, INT_MAX, true);
        addStdFunc("strip", "string", "string s", 1, 1);
        addStdFunc("lstrip", "string", "string s", 1, 1);
        addStdFunc("rstrip", "string", "string s", 1, 1);
        addStdFunc("split", "array<string>", "string s, string sep", 2, 2);
        addStdFunc("regexp", "var", "string pattern", 1, 1);
        addStdFunc("Assert", "void", "var cond, ...", 1, INT_MAX, true);
        addStdFunc("assert", "void", "var cond, ...", 1, INT_MAX, true);
        addStdFunc("Vector", "vector", "float x = 0, float y = 0, float z = 0", 0, 3);
        addStdFunc("print", "void", "...", 0, INT_MAX, true);
        addStdFunc("printf", "void", "string fmt, ...", 1, INT_MAX, true);
        addStdFunc("printl", "void", "...", 0, INT_MAX, true);
        addStdFunc("printt", "void", "...", 0, INT_MAX, true);
        addStdFunc("Warning", "void", "...", 0, INT_MAX, true);
        addStdFunc("IsValid", "bool", "var val", 1, 1);
        addStdFunc("type", "string", "var val", 1, 1);
        addStdFunc("array", "array", "int size, var fill = null", 1, 2);
        addStdFunc("arrayofsize", "array", "int size, var fill = null", 1, 2);
        addStdFunc("GetFunctionSignature", "string", "var fn", 1, 1);
        addStdFunc("AnglesToForward", "vector", "vector angles", 1, 1);
        addStdFunc("AnglesToRight", "vector", "vector angles", 1, 1);
        addStdFunc("AnglesToUp", "vector", "vector angles", 1, 1);
        addStdFunc("AnglesCompose", "vector", "vector a, vector b", 2, 2);
        addStdFunc("AnglesInverse", "vector", "vector a", 1, 1);
        addStdFunc("AnglesLerp", "vector", "vector a, vector b, float frac", 3, 3);
        addStdFunc("VectorToAngles", "vector", "vector vec", 1, 1);
        addStdFunc("VectorRotate", "vector", "vector vec, vector angles", 2, 2);
        addStdFunc("Length", "float", "vector v", 1, 1);
        addStdFunc("LengthSqr", "float", "vector v", 1, 1);
        addStdFunc("Length2D", "float", "vector v", 1, 1);
        addStdFunc("Length2DSqr", "float", "vector v", 1, 1);
        addStdFunc("DotProduct", "float", "vector a, vector b", 2, 2);
        addStdFunc("DotProduct2D", "float", "vector a, vector b", 2, 2);
        addStdFunc("CrossProduct", "vector", "vector a, vector b", 2, 2);
        addStdFunc("Normalize", "vector", "vector v", 1, 1);
        addStdFunc("Distance", "float", "vector a, vector b", 2, 2);
        addStdFunc("DistanceSqr", "float", "vector a, vector b", 2, 2);
        addStdFunc("Distance2D", "float", "vector a, vector b", 2, 2);
        addStdFunc("Distance2DSqr", "float", "vector a, vector b", 2, 2);
        addStdFunc("Obfuscate", "var", "var val, var seed = 0", 1, 2);
        addStdFunc("RegisterSignal", "void", "string sig", 1, 1);
        addStdFunc("IsValidSignal", "bool", "string sig", 1, 1);
        addStdFunc("Wait", "void", "float time", 1, 1);
        addStdFunc("WaitSignal", "table", "var ent, string sig, ...", 2, INT_MAX, true);
        addStdFunc("WaitSignalTimeout", "table", "var ent, float timeout, string sig, ...", 3, INT_MAX, true);
        addStdFunc("WaitSignalForever", "table", "var ent, string sig, ...", 2, INT_MAX, true);
        addStdFunc("signum", "float", "float x", 1, 1);
        addStdFunc("deg_sin", "float", "float deg", 1, 1);
        addStdFunc("deg_cos", "float", "float deg", 1, 1);
        addStdFunc("deg_tan", "float", "float deg", 1, 1);
        addStdFunc("deg_asin", "float", "float x", 1, 1);
        addStdFunc("deg_acos", "float", "float x", 1, 1);
        addStdFunc("deg_atan", "float", "float x", 1, 1);
        addStdFunc("deg_atan2", "float", "float y, float x", 2, 2);
        addStdFunc("Signal", "void", "var ent, string sig, ...", 2, INT_MAX, true);
        addStdFunc("EndSignal", "void", "var ent, string sig, ...", 2, INT_MAX, true);
        addStdFunc("OnThreadEnd", "void", "var fn", 1, 1);
        addStdFunc("WaitFrame", "void", "", 0, 0);
        addStdFunc("WaitForever", "void", "", 0, 0);
        addStdFunc("WaitEndFrame", "void", "", 0, 0);
        addStdFunc("GetStack", "string", "int skip = 0", 0, 1);
        addStdFunc("DumpStack", "void", "int skip = 0", 0, 1);
        addStdFunc("ThreadHasSignal", "bool", "var ent, string sig", 2, 2);
        addStdFunc("SetThreadName", "void", "string name", 1, 1);
        addStdFunc("IsNewThread", "bool", "", 0, 0);
        addStdFunc("AssertIsNewThread", "void", "", 0, 0);
        addStdFunc("AssertNotNewThread", "void", "", 0, 0);

        // Built-in constants / implicit keywords with exact types
        const std::pair<const char*, const char*> stdConsts[] = {
            { "PI", "float" }, { "FLT_MAX", "float" }, { "FLT_MIN", "float" }, { "FLT_EPSILON", "float" },
            { "RAND_MAX", "int" }, { "INT_MAX", "int" }, { "INT_MIN", "int" },
            { "SERVER", "bool" }, { "CLIENT", "bool" }, { "UI", "bool" },
            { "MP", "bool" }, { "SP", "bool" }, { "DEV", "bool" }, { "DEVELOPER", "bool" },
            { "LISTEN_SERVER", "bool" }, { "PC_PROG", "bool" }, { "CONSOLE_PROG", "bool" },
            { "DURANGO_PROG", "bool" }, { "PS4_PROG", "bool" }, { "LOBBY", "bool" },
            { "_version_", "string" }, { "_intsize_", "int" }, { "_floatsize_", "int" }, { "_charsize_", "int" },
            { "this", "var" }, { "base", "var" }, { "vargv", "array" }, { "vargc", "int" }
        };
        for (const auto& [c, ct] : stdConsts)
        {
            if (constants.find(c) == constants.end())
                constants[c] = ct;
        }

        // Common native C++ structs passed/returned by engine APIs
        const char* extraNativeTypes[] = {
            "TraceResults", "VisibleEntityInCone", "GRXUserInfo", "GRXScriptOffer",
            "Party", "PartyMember", "PartyMemberInfo", "CommunityUserInfo", "CommunityFriendsData",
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

    bool NativeAPI::IsClassDerivedFrom(const std::string& derived, const std::string& base) const
    {
        if (derived == base) return true;
        std::string cur = derived;
        int guard = 0;
        while (!cur.empty() && guard++ < 16)
        {
            if (cur == base) return true;
            auto it = classes.find(cur);
            if (it == classes.end()) break;
            cur = it->second.baseName;
        }
        return false;
    }
}
