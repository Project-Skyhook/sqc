#include "compiler.hpp"
#include "preprocessor.hpp"
#include <algorithm>
#include <chrono>
#include <climits>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>

namespace fs = std::filesystem;

namespace sqc
{
    namespace
    {
        bool IsBuiltinTypeName(const std::string& s)
        {
            static const std::unordered_set<std::string> kBuiltins = {
                "void", "int", "float", "bool", "string", "vector", "asset",
                "entity", "var", "table", "array", "Obfuscate", "structdef",
                "functionref", "thread", "userdata"
            };
            return kBuiltins.count(s) > 0;
        }

        // Helper for parsing tokens inside a single ScriptUnit
        struct TokenCursor
        {
            const std::vector<Token>& toks;
            size_t pos = 0;

            const Token& Peek(size_t off = 0) const
            {
                if (pos + off < toks.size()) return toks[pos + off];
                return toks.back(); // Eof
            }
            const Token& Prev() const
            {
                return (pos > 0) ? toks[pos - 1] : toks.front();
            }
            bool AtEnd() const { return Peek().kind == TokKind::Eof; }
            const Token& Advance()
            {
                const Token& t = Peek();
                if (pos + 1 < toks.size()) ++pos;
                return t;
            }
            bool Check(TokKind k) const { return Peek().kind == k; }
            bool Match(TokKind k)
            {
                if (Check(k)) { Advance(); return true; }
                return false;
            }
        };

        // Non-destructive Respawn Squirrel type parser:
        // Matches: [const] BaseType [ < Type, ... > ] [ functionref ( ... ) ] [ ornull ] [ & ]
        // Note: handles >> splitting inside nested generics like array<array<int>>
        bool TryScanType(
            const std::vector<Token>& toks,
            size_t& idx,
            const std::function<bool(const std::string&)>& isTypeName,
            std::string* outBaseType = nullptr,
            bool allowUnknownIdentAsType = false)
        {
            size_t p = idx;
            auto peek = [&](size_t off = 0) -> const Token&
            {
                return (p + off < toks.size()) ? toks[p + off] : toks.back();
            };

            // Optional leading `const`
            if (peek().kind == TokKind::KwConst)
            {
                // Make sure it's not `const NAME = ...`
                if (peek(1).kind == TokKind::Identifier &&
                    (isTypeName(peek(1).text) || allowUnknownIdentAsType) &&
                    peek(2).kind != TokKind::Assign)
                {
                    ++p;
                }
                else
                {
                    return false;
                }
            }

            if (peek().kind == TokKind::KwFunctionref)
            {
                // bare `functionref` or `functionref( ... )`
                ++p;
                if (peek().kind == TokKind::LParen)
                {
                    int depth = 1; ++p;
                    while (p < toks.size() && depth > 0 && toks[p].kind != TokKind::Eof)
                    {
                        if (toks[p].kind == TokKind::LParen) ++depth;
                        else if (toks[p].kind == TokKind::RParen) --depth;
                        ++p;
                    }
                }
                if (peek().kind == TokKind::KwOrnull) ++p;
                if (outBaseType) *outBaseType = "functionref";
                idx = p;
                return true;
            }

            if (peek().kind == TokKind::KwStructdef)
            {
                ++p;
                if (peek().kind == TokKind::KwOrnull) ++p;
                if (outBaseType) *outBaseType = "structdef";
                idx = p;
                return true;
            }

            if (peek().kind != TokKind::Identifier)
                return false;

            const std::string& base = peek().text;
            if (!isTypeName(base) && !allowUnknownIdentAsType)
                return false;

            std::string resultType = base;
            ++p;

            // Optional generic arguments `< ... >` (only for array, table, Obfuscate, etc.)
            if (peek().kind == TokKind::Lt &&
                (base == "array" || base == "table" || base == "Obfuscate" || base == "asset"))
            {
                int angleDepth = 1;
                ++p;
                while (p < toks.size() && angleDepth > 0 && toks[p].kind != TokKind::Eof)
                {
                    TokKind k = toks[p].kind;
                    if (k == TokKind::Lt) ++angleDepth;
                    else if (k == TokKind::Gt) --angleDepth;
                    else if (k == TokKind::Shr) { angleDepth -= 2; }
                    else if (k == TokKind::UShr) { angleDepth -= 3; }
                    else if (k == TokKind::LParen)
                    {
                        int pd = 1; ++p;
                        while (p < toks.size() && pd > 0 && toks[p].kind != TokKind::Eof)
                        {
                            if (toks[p].kind == TokKind::LParen) ++pd;
                            else if (toks[p].kind == TokKind::RParen) --pd;
                            ++p;
                        }
                        continue;
                    }
                    else if (k == TokKind::Semicolon || k == TokKind::LBrace || k == TokKind::RBrace)
                    {
                        return false; // Not a valid generic type
                    }
                    ++p;
                }
                if (angleDepth > 0) return false;
            }

            // Optional `&` reference, `ornull`, and fixed-size array brackets `[ expr ]` in any order
            // Handles: `XPEventData[N]`, `ItemFlavor&[N]`, `PIPSlotState ornull[1]`, `entity ornull`
            for (;;)
            {
                if (peek().kind == TokKind::BitAnd) { ++p; continue; }
                if (peek().kind == TokKind::KwOrnull) { ++p; continue; }
                if (peek().kind == TokKind::LBracket)
                {
                    int bDepth = 1;
                    ++p;
                    while (p < toks.size() && bDepth > 0 && toks[p].kind != TokKind::Eof)
                    {
                        if (toks[p].kind == TokKind::LBracket) ++bDepth;
                        else if (toks[p].kind == TokKind::RBracket) --bDepth;
                        else if (toks[p].kind == TokKind::Semicolon || toks[p].kind == TokKind::LBrace || toks[p].kind == TokKind::RBrace)
                            return false;
                        ++p;
                    }
                    if (bDepth > 0) return false;
                    resultType = "array";
                    continue;
                }
                break;
            }

            // Optional `functionref( ... )` suffix (e.g. `void functionref( entity )`, `entity ornull functionref( ... )`)
            if (peek().kind == TokKind::KwFunctionref)
            {
                resultType = "functionref";
                ++p;
                if (peek().kind == TokKind::LParen)
                {
                    int depth = 1; ++p;
                    while (p < toks.size() && depth > 0 && toks[p].kind != TokKind::Eof)
                    {
                        if (toks[p].kind == TokKind::LParen) ++depth;
                        else if (toks[p].kind == TokKind::RParen) --depth;
                        ++p;
                    }
                }
                while (peek().kind == TokKind::KwOrnull || peek().kind == TokKind::BitAnd) ++p;
                while (peek().kind == TokKind::LBracket)
                {
                    int bDepth = 1; ++p;
                    while (p < toks.size() && bDepth > 0 && toks[p].kind != TokKind::Eof)
                    {
                        if (toks[p].kind == TokKind::LBracket) ++bDepth;
                        else if (toks[p].kind == TokKind::RBracket) --bDepth;
                        ++p;
                    }
                    resultType = "array";
                }
            }

            if (outBaseType) *outBaseType = resultType;
            idx = p;
            return true;
        }

        // Skip a balanced `{ ... }` block starting at `{`
        void SkipBraceBlock(const std::vector<Token>& toks, size_t& idx)
        {
            if (idx >= toks.size() || toks[idx].kind != TokKind::LBrace) return;
            int depth = 1;
            ++idx;
            while (idx < toks.size() && depth > 0 && toks[idx].kind != TokKind::Eof)
            {
                if (toks[idx].kind == TokKind::LBrace) ++depth;
                else if (toks[idx].kind == TokKind::RBrace) --depth;
                ++idx;
            }
        }

        // Skip a balanced `( ... )` group starting at `(`
        void SkipParenGroup(const std::vector<Token>& toks, size_t& idx)
        {
            if (idx >= toks.size() || toks[idx].kind != TokKind::LParen) return;
            int depth = 1;
            ++idx;
            while (idx < toks.size() && depth > 0 && toks[idx].kind != TokKind::Eof)
            {
                if (toks[idx].kind == TokKind::LParen) ++depth;
                else if (toks[idx].kind == TokKind::RParen) --depth;
                ++idx;
            }
        }

        // Count parameters in `( ... )` starting at `(`
        void ScanFuncParamList(
            const std::vector<Token>& toks,
            size_t& idx,
            const std::function<bool(const std::string&)>& isTypeName,
            int& minArgs,
            int& maxArgs,
            bool& variadic,
            std::vector<std::pair<std::string, std::string>>* outParams = nullptr)
        {
            minArgs = 0; maxArgs = 0; variadic = false;
            if (idx >= toks.size() || toks[idx].kind != TokKind::LParen) return;
            ++idx; // skip '('

            while (idx < toks.size() && toks[idx].kind != TokKind::RParen && toks[idx].kind != TokKind::Eof)
            {
                if (toks[idx].kind == TokKind::Ellipsis)
                {
                    variadic = true;
                    maxArgs = INT_MAX;
                    ++idx;
                    if (idx < toks.size() && toks[idx].kind == TokKind::Comma) ++idx;
                    continue;
                }

                // Scan single parameter up to top-level ',' or ')'
                size_t pStart = idx;
                std::string pType = "var";
                std::string pName;
                bool hasDefault = false;

                // Try parsing optional type followed by param name
                size_t typeEnd = idx;
                std::string scannedType;
                if (TryScanType(toks, typeEnd, isTypeName, &scannedType, /*allowUnknown=*/true) &&
                    typeEnd < toks.size() && toks[typeEnd].kind == TokKind::Identifier)
                {
                    pType = scannedType;
                    pName = toks[typeEnd].text;
                    idx = typeEnd + 1;
                }
                else if (toks[idx].kind == TokKind::Identifier)
                {
                    pName = toks[idx].text;
                    ++idx;
                }

                // Advance to top-level ',' or ')', checking for '=' default value
                // Track `< ... >` angle depth for default vector literals like `vector origin = <0,0,0>`!
                int pDepth = 0, bDepth = 0, cDepth = 0, aDepth = 0;
                while (idx < toks.size() && toks[idx].kind != TokKind::Eof)
                {
                    TokKind k = toks[idx].kind;
                    if (pDepth == 0 && bDepth == 0 && cDepth == 0 && aDepth == 0)
                    {
                        if (k == TokKind::RParen || k == TokKind::Comma) break;
                        if (k == TokKind::Assign) hasDefault = true;
                    }
                    if (k == TokKind::LParen) ++pDepth;
                    else if (k == TokKind::RParen && pDepth > 0) --pDepth;
                    else if (k == TokKind::LBracket) ++bDepth;
                    else if (k == TokKind::RBracket && bDepth > 0) --bDepth;
                    else if (k == TokKind::LBrace) ++cDepth;
                    else if (k == TokKind::RBrace && cDepth > 0) --cDepth;
                    else if (hasDefault && (k == TokKind::Lt || k == TokKind::NewSlot)) ++aDepth;
                    else if (hasDefault && k == TokKind::Gt && aDepth > 0) --aDepth;
                    ++idx;
                }

                if (idx == pStart) { ++idx; continue; }

                if (!hasDefault) ++minArgs;
                if (!variadic) ++maxArgs;
                if (outParams && !pName.empty())
                    outParams->push_back({ pName, pType });

                if (idx < toks.size() && toks[idx].kind == TokKind::Comma)
                    ++idx;
            }

            if (idx < toks.size() && toks[idx].kind == TokKind::RParen)
                ++idx;
            if (variadic) maxArgs = INT_MAX;
        }
    }

    VMCompiler::VMCompiler(VMKind vm, const NativeAPI& nativeApi)
        : m_vm(vm), m_api(nativeApi)
    {
        for (const auto& [cname, _] : m_api.classes)
            m_knownTypeNames.insert(cname);
        for (const auto& [ename, _] : m_api.enums)
            m_knownTypeNames.insert(ename);
        for (const auto& nt : m_api.nativeTypes)
            m_knownTypeNames.insert(nt);
    }

    bool VMCompiler::IsKnownTypeName(const ScriptUnit& unit, const std::string& name) const
    {
        if (IsBuiltinTypeName(name)) return true;
        if (m_knownTypeNames.count(name)) return true;
        if (m_globalStructs.count(name) || m_globalEnums.count(name) || m_globalTypedefs.count(name)) return true;
        if (unit.fileStructs.count(name) || unit.fileEnums.count(name) || unit.fileTypedefs.count(name)) return true;
        return false;
    }

    std::string VMCompiler::ResolveTypedef(const ScriptUnit& unit, const std::string& typeName) const
    {
        std::string cur = typeName;
        for (int i = 0; i < 8; ++i)
        {
            if (auto it = unit.fileTypedefs.find(cur); it != unit.fileTypedefs.end()) { cur = it->second; continue; }
            if (auto it = m_globalTypedefs.find(cur); it != m_globalTypedefs.end()) { cur = it->second; continue; }
            break;
        }
        return cur;
    }

    const StructInfo* VMCompiler::FindStruct(const ScriptUnit& unit, const std::string& name) const
    {
        std::string resolved = ResolveTypedef(unit, name);
        if (auto it = unit.fileStructs.find(resolved); it != unit.fileStructs.end()) return &it->second;
        if (auto it = m_globalStructs.find(resolved); it != m_globalStructs.end()) return &it->second;
        return nullptr;
    }

    const EnumInfo* VMCompiler::FindEnum(const ScriptUnit& unit, const std::string& name) const
    {
        if (auto it = unit.fileEnums.find(name); it != unit.fileEnums.end()) return &it->second;
        if (auto it = m_globalEnums.find(name); it != m_globalEnums.end()) return &it->second;
        return nullptr;
    }

    const FuncSig* VMCompiler::FindFunction(const ScriptUnit& unit, const std::string& name) const
    {
        if (auto it = unit.fileFuncs.find(name); it != unit.fileFuncs.end()) return &it->second;
        if (auto it = m_globalFuncs.find(name); it != m_globalFuncs.end()) return &it->second;
        if (auto it = m_api.functions.find(name); it != m_api.functions.end()) return &it->second;
        return nullptr;
    }

    bool VMCompiler::HasGlobalOrNativeSymbol(const ScriptUnit& unit, const std::string& name) const
    {
        if (unit.fileVars.count(name) || unit.fileConsts.count(name) || unit.fileFuncs.count(name) ||
            unit.fileEnums.count(name) || unit.fileStructs.count(name) || unit.fileTypedefs.count(name))
            return true;
        if (m_globalVars.count(name) || m_globalConsts.count(name) || m_globalFuncs.count(name) ||
            m_globalEnums.count(name) || m_globalStructs.count(name) || m_globalTypedefs.count(name))
            return true;
        if (m_api.functions.count(name) || m_api.constants.count(name) || m_api.enums.count(name) ||
            m_api.classes.count(name) || m_api.rootGlobals.count(name))
            return true;
        if (IsBuiltinTypeName(name))
            return true;
        return false;
    }

    // =========================================================================
    // Pass 1: Index all top-level declarations across the unit
    // =========================================================================
    void VMCompiler::IndexUnitPass1(ScriptUnit& unit, std::vector<Diagnostic>& /*diagnostics*/)
    {
        const auto& toks = unit.tokens;
        size_t i = 0;

        auto isType = [&](const std::string& s) -> bool { return IsKnownTypeName(unit, s); };

        auto parseStructBody = [&](StructInfo& si, auto& selfRef) -> void
        {
            if (i >= toks.size() || toks[i].kind != TokKind::LBrace) return;
            ++i; // '{'
            while (i < toks.size() && toks[i].kind != TokKind::RBrace && toks[i].kind != TokKind::Eof)
            {
                if (toks[i].kind == TokKind::Semicolon || toks[i].kind == TokKind::Comma) { ++i; continue; }

                // Nested anonymous struct field: `struct { ... } fieldName`
                if (toks[i].kind == TokKind::KwStruct && i + 1 < toks.size() && toks[i + 1].kind == TokKind::LBrace)
                {
                    ++i;
                    StructInfo nested;
                    nested.name = "$nested_" + std::to_string(++m_anonStructCounter);
                    selfRef(nested, selfRef);
                    if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                    {
                        std::string fname = toks[i].text;
                        ++i;
                        si.fields[fname] = nested.name;
                        unit.fileStructs[nested.name] = std::move(nested);
                    }
                    continue;
                }

                // Typed struct field: `<Type> fieldName [ = defaultExpr ]`
                size_t tEnd = i;
                std::string fType;
                if (TryScanType(toks, tEnd, isType, &fType, /*allowUnknown=*/true) &&
                    tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                {
                    std::string fName = toks[tEnd].text;
                    si.fields[fName] = fType;
                    i = tEnd + 1;

                    // Optional default initializer (`= ...`), comma or semicolon terminates field
                    while (i < toks.size() && toks[i].kind != TokKind::RBrace && toks[i].kind != TokKind::Eof)
                    {
                        if (toks[i].kind == TokKind::Semicolon || toks[i].kind == TokKind::Comma) { ++i; break; }
                        if (toks[i].kind == TokKind::Assign)
                        {
                            ++i;
                            // Skip default initializer up to newline/semicolon/comma/closing brace (respecting nesting)
                            int pd = 0, bd = 0, cd = 0;
                            while (i < toks.size() && toks[i].kind != TokKind::Eof)
                            {
                                TokKind k = toks[i].kind;
                                if (pd == 0 && bd == 0 && cd == 0)
                                {
                                    if (k == TokKind::RBrace || k == TokKind::Semicolon || k == TokKind::Comma) break;
                                    if (toks[i].precededByNewline && i > 0 &&
                                        toks[i - 1].kind != TokKind::Assign && toks[i - 1].kind != TokKind::Comma &&
                                        toks[i - 1].kind != TokKind::Plus && toks[i - 1].kind != TokKind::Minus &&
                                        toks[i - 1].kind != TokKind::BitOr && toks[i - 1].kind != TokKind::BitAnd)
                                        break;
                                }
                                if (k == TokKind::LParen) ++pd;
                                else if (k == TokKind::RParen && pd > 0) --pd;
                                else if (k == TokKind::LBracket) ++bd;
                                else if (k == TokKind::RBracket && bd > 0) --bd;
                                else if (k == TokKind::LBrace) ++cd;
                                else if (k == TokKind::RBrace && cd > 0) --cd;
                                ++i;
                            }
                            if (i < toks.size() && (toks[i].kind == TokKind::Comma || toks[i].kind == TokKind::Semicolon)) ++i;
                            break;
                        }
                        break;
                    }
                    continue;
                }

                // Untyped field or unknown line inside struct
                if (toks[i].kind == TokKind::LBrace) { SkipBraceBlock(toks, i); continue; }
                ++i;
            }
            if (i < toks.size() && toks[i].kind == TokKind::RBrace) ++i;
        };

        auto scanClassRegistrationBody = [&](size_t bodyStart, size_t bodyEnd)
        {
            // Scan inside CodeCallback_RegisterClass_<Class> for:
            //   ClassName.field <- expr
            //   function ClassName::Method( ... )
            for (size_t k = bodyStart; k < bodyEnd; ++k)
            {
                if (toks[k].kind == TokKind::KwFunction &&
                    k + 3 < bodyEnd &&
                    toks[k + 1].kind == TokKind::Identifier &&
                    toks[k + 2].kind == TokKind::DoubleColon &&
                    (toks[k + 3].kind == TokKind::Identifier || toks[k + 3].kind == TokKind::KwConstructor))
                {
                    const std::string& cname = toks[k + 1].text;
                    const std::string& mname = toks[k + 3].text;
                    auto& cls = m_api.classes[cname];
                    if (cls.name.empty()) cls.name = cname;
                    if (cls.methods.find(mname) == cls.methods.end())
                    {
                        FuncSig msig;
                        msig.name = mname;
                        msig.returnType = "var";
                        msig.definedFile = unit.relPath;
                        msig.definedLine = toks[k + 3].line;
                        size_t pIdx = k + 4;
                        if (mname == "WaitSignal" || mname == "EndSignal" || mname == "Signal")
                        {
                            msig.minArgs = 1;
                            msig.maxArgs = INT_MAX;
                            msig.variadic = true;
                        }
                        else if (pIdx < bodyEnd && toks[pIdx].kind == TokKind::LParen)
                            ScanFuncParamList(toks, pIdx, isType, msig.minArgs, msig.maxArgs, msig.variadic);
                        else
                            msig.unknownArity = true;
                        cls.methods[mname] = std::move(msig);
                    }
                }
                else if (toks[k].kind == TokKind::Identifier &&
                         k + 3 < bodyEnd &&
                         toks[k + 1].kind == TokKind::Dot &&
                         toks[k + 2].kind == TokKind::Identifier &&
                         toks[k + 3].kind == TokKind::NewSlot)
                {
                    const std::string& cname = toks[k].text;
                    const std::string& fname = toks[k + 2].text;
                    if (m_api.classes.count(cname))
                    {
                        auto& cls = m_api.classes[cname];
                        cls.scriptFields.insert(fname);
                        // Also add as method alias if assigned from another method or function (e.g. CBaseEntity.__KeyValueFromString <- CBaseEntity.SetValueForKey)
                        FuncSig msig;
                        msig.name = fname;
                        msig.returnType = "var";
                        msig.variadic = true;
                        msig.unknownArity = true;
                        msig.maxArgs = INT_MAX;
                        if (cls.methods.find(fname) == cls.methods.end())
                            cls.methods[fname] = std::move(msig);
                    }
                }
            }
        };

        while (i < toks.size() && toks[i].kind != TokKind::Eof)
        {
            if (toks[i].kind == TokKind::Semicolon) { ++i; continue; }

            if (toks[i].kind == TokKind::KwUntyped) { unit.isUntyped = true; ++i; continue; }
            if (toks[i].kind == TokKind::KwGlobalizeAll) { unit.globalizeAll = true; ++i; continue; }
            if (toks[i].kind == TokKind::KwGlobalizeTyped) { unit.globalizeTyped = true; ++i; continue; }

            bool isGlobal = false;
            if (toks[i].kind == TokKind::KwGlobal) { isGlobal = true; ++i; }

            if (i >= toks.size() || toks[i].kind == TokKind::Eof) break;

            // `global function Name` forward declaration vs `[untyped] function Name(...) { ... }`
            if (toks[i].kind == TokKind::KwFunction)
            {
                ++i;
                if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                {
                    std::string fnName = toks[i].text;
                    int fnLine = toks[i].line;
                    ++i;

                    // Handle `function Class::Method(...)`
                    if (i < toks.size() && toks[i].kind == TokKind::DoubleColon &&
                        i + 1 < toks.size() && toks[i + 1].kind == TokKind::Identifier)
                    {
                        std::string mname = toks[i + 1].text;
                        i += 2;
                        auto& cls = m_api.classes[fnName];
                        if (cls.name.empty()) cls.name = fnName;
                        FuncSig msig;
                        msig.name = mname;
                        msig.returnType = "var";
                        msig.definedFile = unit.relPath;
                        msig.definedLine = fnLine;
                        if (i < toks.size() && toks[i].kind == TokKind::LParen)
                            ScanFuncParamList(toks, i, isType, msig.minArgs, msig.maxArgs, msig.variadic);
                        cls.methods[mname] = std::move(msig);
                        if (i < toks.size() && toks[i].kind == TokKind::LBrace) SkipBraceBlock(toks, i);
                        continue;
                    }

                    // Forward declaration: `global function Foo` (NOT followed by `(`)
                    if (isGlobal && (i >= toks.size() || toks[i].kind != TokKind::LParen))
                    {
                        unit.declaredGlobalFuncs[fnName] = fnLine;
                        continue;
                    }

                    // Untyped function definition: `function Foo( ... ) { ... }`
                    FuncSig sig;
                    sig.name = fnName;
                    sig.returnType = "var";
                    sig.definedFile = unit.relPath;
                    sig.definedLine = fnLine;
                    if (i < toks.size() && toks[i].kind == TokKind::LParen)
                        ScanFuncParamList(toks, i, isType, sig.minArgs, sig.maxArgs, sig.variadic);
                    // Optional capture list `: ( ... )`
                    if (i < toks.size() && toks[i].kind == TokKind::Colon)
                    {
                        ++i;
                        if (i < toks.size() && toks[i].kind == TokKind::LParen) SkipParenGroup(toks, i);
                    }

                    size_t bodyStart = i;
                    if (i < toks.size() && toks[i].kind == TokKind::LBrace)
                        SkipBraceBlock(toks, i);
                    size_t bodyEnd = i;

                    if (fnName.rfind("CodeCallback_RegisterClass_", 0) == 0)
                        scanClassRegistrationBody(bodyStart, bodyEnd);

                    bool exportFn = isGlobal || unit.globalizeAll || unit.declaredGlobalFuncs.count(fnName) > 0;
                    unit.fileFuncs[fnName] = sig;
                    if (exportFn)
                        m_globalFuncs[fnName] = std::move(sig);
                    continue;
                }
            }

            // `struct Name { ... }` or `struct { ... } varName`
            if (toks[i].kind == TokKind::KwStruct)
            {
                int sLine = toks[i].line;
                ++i;
                if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                {
                    std::string sName = toks[i].text;
                    ++i;
                    StructInfo si;
                    si.name = sName;
                    si.isGlobal = isGlobal;
                    si.definedFile = unit.relPath;
                    si.definedLine = sLine;
                    if (i < toks.size() && toks[i].kind == TokKind::LBrace)
                        parseStructBody(si, parseStructBody);

                    unit.fileStructs[sName] = si;
                    if (isGlobal)
                    {
                        m_globalStructs[sName] = std::move(si);
                        m_knownTypeNames.insert(sName);
                    }
                    continue;
                }
                else if (i < toks.size() && toks[i].kind == TokKind::LBrace)
                {
                    StructInfo si;
                    si.name = "$anon_" + std::to_string(++m_anonStructCounter);
                    si.isGlobal = isGlobal;
                    si.definedFile = unit.relPath;
                    si.definedLine = sLine;
                    parseStructBody(si, parseStructBody);
                    if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                    {
                        std::string varName = toks[i].text;
                        ++i;
                        std::string sType = si.name;
                        unit.fileStructs[sType] = si;
                        unit.fileVars[varName] = sType;
                        if (isGlobal)
                        {
                            m_globalStructs[sType] = std::move(si);
                            m_globalVars[varName] = sType;
                        }
                    }
                    continue;
                }
            }

            // `enum Name { A, B = 2, ... }`
            if (toks[i].kind == TokKind::KwEnum)
            {
                int eLine = toks[i].line;
                ++i;
                if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                {
                    std::string eName = toks[i].text;
                    ++i;
                    EnumInfo ei;
                    ei.name = eName;
                    ei.isGlobal = isGlobal;
                    ei.definedFile = unit.relPath;
                    ei.definedLine = eLine;

                    if (i < toks.size() && toks[i].kind == TokKind::LBrace)
                    {
                        ++i;
                        while (i < toks.size() && toks[i].kind != TokKind::RBrace && toks[i].kind != TokKind::Eof)
                        {
                            if (toks[i].kind == TokKind::Comma || toks[i].kind == TokKind::Semicolon) { ++i; continue; }
                            if (toks[i].kind == TokKind::Identifier)
                            {
                                ei.members.insert(toks[i].text);
                                ++i;
                                // Optional `= expr`
                                if (i < toks.size() && toks[i].kind == TokKind::Assign)
                                {
                                    ++i;
                                    int pd = 0;
                                    while (i < toks.size() && toks[i].kind != TokKind::Eof)
                                    {
                                        TokKind k = toks[i].kind;
                                        if (pd == 0 && (k == TokKind::Comma || k == TokKind::RBrace || k == TokKind::Semicolon)) break;
                                        if (pd == 0 && toks[i].precededByNewline && toks[i].kind == TokKind::Identifier)
                                        {
                                            // Check if previous token ended the value expr
                                            TokKind pk = toks[i - 1].kind;
                                            if (pk == TokKind::IntLit || pk == TokKind::Identifier || pk == TokKind::RParen)
                                                break;
                                        }
                                        if (k == TokKind::LParen) ++pd;
                                        else if (k == TokKind::RParen && pd > 0) --pd;
                                        ++i;
                                    }
                                }
                                continue;
                            }
                            ++i;
                        }
                        if (i < toks.size() && toks[i].kind == TokKind::RBrace) ++i;
                    }

                    unit.fileEnums[eName] = ei;
                    if (isGlobal)
                    {
                        m_globalEnums[eName] = std::move(ei);
                        m_knownTypeNames.insert(eName);
                    }
                    continue;
                }
            }

            // `typedef Alias TargetType`
            if (toks[i].kind == TokKind::KwTypedef)
            {
                ++i;
                if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                {
                    std::string alias = toks[i].text;
                    ++i;
                    std::string target = "var";
                    size_t tEnd = i;
                    if (TryScanType(toks, tEnd, isType, &target, /*allowUnknown=*/true))
                        i = tEnd;
                    unit.fileTypedefs[alias] = target;
                    if (isGlobal)
                    {
                        m_globalTypedefs[alias] = target;
                        m_knownTypeNames.insert(alias);
                    }
                    continue;
                }
            }

            // `const [Type] Name = expr`
            if (toks[i].kind == TokKind::KwConst)
            {
                ++i;
                std::string cType = "var";
                std::string cName;
                size_t tEnd = i;
                std::string scanned;
                if (TryScanType(toks, tEnd, isType, &scanned, /*allowUnknown=*/true) &&
                    tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                {
                    cType = scanned;
                    cName = toks[tEnd].text;
                    i = tEnd + 1;
                }
                else if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                {
                    cName = toks[i].text;
                    ++i;
                }

                if (!cName.empty())
                {
                    unit.fileConsts[cName] = cType;
                    if (isGlobal) m_globalConsts[cName] = cType;
                }
                // Skip initializer expression
                if (i < toks.size() && toks[i].kind == TokKind::Assign)
                {
                    ++i;
                    int pd = 0, bd = 0, cd = 0;
                    while (i < toks.size() && toks[i].kind != TokKind::Eof)
                    {
                        TokKind k = toks[i].kind;
                        if (pd == 0 && bd == 0 && cd == 0)
                        {
                            if (k == TokKind::Semicolon) { ++i; break; }
                            if (toks[i].precededByNewline && i > 0)
                            {
                                TokKind pk = toks[i - 1].kind;
                                if (pk != TokKind::Assign && pk != TokKind::Plus && pk != TokKind::Minus &&
                                    pk != TokKind::Star && pk != TokKind::Slash && pk != TokKind::BitOr &&
                                    pk != TokKind::BitAnd && pk != TokKind::LogOr && pk != TokKind::LogAnd &&
                                    pk != TokKind::Comma && pk != TokKind::Question && pk != TokKind::Colon)
                                    break;
                            }
                        }
                        if (k == TokKind::LParen) ++pd;
                        else if (k == TokKind::RParen && pd > 0) --pd;
                        else if (k == TokKind::LBracket) ++bd;
                        else if (k == TokKind::RBracket && bd > 0) --bd;
                        else if (k == TokKind::LBrace) ++cd;
                        else if (k == TokKind::RBrace && cd > 0) --cd;
                        ++i;
                    }
                }
                continue;
            }

            // `class Name [extends Base] { ... }`
            if (toks[i].kind == TokKind::KwClass)
            {
                ++i;
                if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                {
                    std::string cname = toks[i].text;
                    ++i;
                    unit.fileVars[cname] = "class";
                    if (isGlobal) m_globalVars[cname] = "class";
                    if (i < toks.size() && toks[i].kind == TokKind::KwExtends) { ++i; if (i < toks.size()) ++i; }
                    if (i < toks.size() && toks[i].kind == TokKind::LBrace) SkipBraceBlock(toks, i);
                    continue;
                }
            }

            // Typed function OR typed top-level variable declaration:
            // `<Type> function Name( ... ) { ... }`
            // `<Type> varName [= ...]`
            size_t tEnd = i;
            std::string retType;
            if (TryScanType(toks, tEnd, isType, &retType, /*allowUnknown=*/true))
            {
                if (tEnd < toks.size() && toks[tEnd].kind == TokKind::KwFunction &&
                    tEnd + 1 < toks.size() && toks[tEnd + 1].kind == TokKind::Identifier)
                {
                    std::string fnName = toks[tEnd + 1].text;
                    int fnLine = toks[tEnd + 1].line;
                    i = tEnd + 2;

                    FuncSig sig;
                    sig.name = fnName;
                    sig.returnType = retType;
                    sig.definedFile = unit.relPath;
                    sig.definedLine = fnLine;
                    if (i < toks.size() && toks[i].kind == TokKind::LParen)
                        ScanFuncParamList(toks, i, isType, sig.minArgs, sig.maxArgs, sig.variadic);
                    if (i < toks.size() && toks[i].kind == TokKind::Colon)
                    {
                        ++i;
                        if (i < toks.size() && toks[i].kind == TokKind::LParen) SkipParenGroup(toks, i);
                    }

                    size_t bodyStart = i;
                    if (i < toks.size() && toks[i].kind == TokKind::LBrace)
                        SkipBraceBlock(toks, i);
                    size_t bodyEnd = i;

                    if (fnName.rfind("CodeCallback_RegisterClass_", 0) == 0)
                        scanClassRegistrationBody(bodyStart, bodyEnd);

                    bool exportFn = isGlobal || unit.globalizeAll || unit.globalizeTyped ||
                                    unit.declaredGlobalFuncs.count(fnName) > 0;
                    unit.fileFuncs[fnName] = sig;
                    if (exportFn)
                        m_globalFuncs[fnName] = std::move(sig);
                    continue;
                }
                else if (tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier &&
                         !toks[tEnd].precededByNewline)
                {
                    std::string vName = toks[tEnd].text;
                    unit.fileVars[vName] = retType;
                    if (isGlobal) m_globalVars[vName] = retType;
                    i = tEnd + 1;
                    // Skip optional `= expr`
                    if (i < toks.size() && (toks[i].kind == TokKind::Assign || toks[i].kind == TokKind::NewSlot))
                    {
                        ++i;
                        int pd = 0, bd = 0, cd = 0;
                        while (i < toks.size() && toks[i].kind != TokKind::Eof)
                        {
                            TokKind k = toks[i].kind;
                            if (pd == 0 && bd == 0 && cd == 0)
                            {
                                if (k == TokKind::Semicolon) { ++i; break; }
                                if (toks[i].precededByNewline && i > 0)
                                {
                                    TokKind pk = toks[i - 1].kind;
                                    if (pk != TokKind::Assign && pk != TokKind::NewSlot && pk != TokKind::Comma &&
                                        pk != TokKind::Plus && pk != TokKind::Minus && pk != TokKind::BitOr)
                                        break;
                                }
                            }
                            if (k == TokKind::LParen) ++pd;
                            else if (k == TokKind::RParen && pd > 0) --pd;
                            else if (k == TokKind::LBracket) ++bd;
                            else if (k == TokKind::RBracket && bd > 0) --bd;
                            else if (k == TokKind::LBrace) ++cd;
                            else if (k == TokKind::RBrace && cd > 0) --cd;
                            ++i;
                        }
                    }
                    continue;
                }
            }

            // Untyped top-level `global name = ...` or `local name = ...` or `name <- ...`
            if (toks[i].kind == TokKind::KwLocal && i + 1 < toks.size() && toks[i + 1].kind == TokKind::Identifier)
            {
                unit.fileVars[toks[i + 1].text] = "var";
                i += 2;
                continue;
            }
            if (isGlobal && toks[i].kind == TokKind::Identifier)
            {
                std::string vName = toks[i].text;
                unit.fileVars[vName] = "var";
                m_globalVars[vName] = "var";
                ++i;
                continue;
            }
            if (toks[i].kind == TokKind::Identifier && i + 1 < toks.size() && toks[i + 1].kind == TokKind::NewSlot)
            {
                unit.fileVars[toks[i].text] = "var";
                m_globalVars[toks[i].text] = "var";
                i += 2;
                continue;
            }

            if (toks[i].kind == TokKind::LBrace) { SkipBraceBlock(toks, i); continue; }
            ++i;
        }
    }

    // =========================================================================
    // Pass 2: Full Recursive-Descent Parser + Semantic Checker
    // =========================================================================
    namespace
    {
        struct ExprResult
        {
            std::string type = "var";
            std::string symbolName; // non-empty if expression is a bare identifier
            bool isEnumType = false;
            bool isClassType = false;
        };

        struct Scope
        {
            std::unordered_map<std::string, std::string> locals;
        };
    }

    void VMCompiler::CheckUnitPass2(ScriptUnit& unit, bool devMode, std::vector<Diagnostic>& diagnostics)
    {
        const auto& toks = unit.tokens;
        TokenCursor cur{ toks, 0 };
        std::vector<Scope> scopes;
        int errorCountForFile = 0;
        int parenNestDepth = 0;
        int assertSuppressDepth = 0;
        constexpr int kMaxErrorsPerFile = 40;

        auto emitDiag = [&](Severity sev, const char* code, const Token& tok, const std::string& msg)
        {
            // When DEVELOPER == 0, Respawn's sqcompiler strips Assert(...) bodies before semantic checks
            if (assertSuppressDepth > 0 && code[2] >= '2')
                return;
            if (sev == Severity::Error && ++errorCountForFile > kMaxErrorsPerFile)
                return;
            diagnostics.push_back({ sev, code, m_vm, unit.relPath, tok.line, tok.col, msg });
        };

        auto isType = [&](const std::string& s) -> bool { return IsKnownTypeName(unit, s); };

        auto lookupLocal = [&](const std::string& name) -> const std::string*
        {
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
            {
                auto found = it->locals.find(name);
                if (found != it->locals.end()) return &found->second;
            }
            return nullptr;
        };

        auto declareLocal = [&](const std::string& name, const std::string& type)
        {
            if (!scopes.empty())
                scopes.back().locals[name] = type;
        };

        auto resolveVarType = [&](const std::string& name) -> std::string
        {
            if (const std::string* lt = lookupLocal(name)) return *lt;
            if (auto it = unit.fileVars.find(name); it != unit.fileVars.end()) return it->second;
            if (auto it = unit.fileConsts.find(name); it != unit.fileConsts.end()) return it->second;
            if (auto it = m_globalVars.find(name); it != m_globalVars.end()) return it->second;
            if (auto it = m_globalConsts.find(name); it != m_globalConsts.end()) return it->second;
            if (auto it = m_api.constants.find(name); it != m_api.constants.end()) return it->second;
            if (auto it = m_api.rootGlobals.find(name); it != m_api.rootGlobals.end()) return it->second;
            return "var";
        };

        // Forward declarations via recursive lambdas
        std::function<void()> parseStmt;
        std::function<void()> parseBlock;
        std::function<ExprResult(int, bool)> parseExpr;
        std::function<ExprResult()> parseUnary;
        std::function<ExprResult()> parsePostfix;
        std::function<ExprResult()> parsePrimary;

        auto parseCallArgs = [&](std::vector<ExprResult>& argTypes, bool isAssertCall = false)
        {
            cur.Match(TokKind::LParen);
            ++parenNestDepth;
            if (isAssertCall && !devMode) ++assertSuppressDepth;
            while (!cur.AtEnd() && !cur.Check(TokKind::RParen))
            {
                argTypes.push_back(parseExpr(0, false));
                if (!cur.Match(TokKind::Comma)) break;
            }
            if (isAssertCall && !devMode) --assertSuppressDepth;
            --parenNestDepth;
            if (!cur.Match(TokKind::RParen))
            {
                emitDiag(Severity::Error, "SQ110", cur.Peek(), "Expected ')' to close argument list");
            }
        };

        auto checkDirectCallArity = [&](const std::string& name, const Token& nameTok, int argCount)
        {
            // Skip if shadowed by local variable or struct/class constructor
            if (lookupLocal(name) != nullptr) return;
            if (FindStruct(unit, name) != nullptr || m_api.classes.count(name)) return;
            if (unit.fileVars.count(name) || m_globalVars.count(name)) return;

            const FuncSig* sig = FindFunction(unit, name);
            if (!sig || sig->unknownArity) return;

            if (argCount < sig->minArgs || (!sig->variadic && argCount > sig->maxArgs))
            {
                std::string expected = sig->variadic
                    ? ("at least " + std::to_string(sig->minArgs))
                    : (sig->minArgs == sig->maxArgs
                        ? std::to_string(sig->minArgs)
                        : (std::to_string(sig->minArgs) + ".." + std::to_string(sig->maxArgs)));
                emitDiag(Severity::Error, sig->isNative ? "SQ301" : "SQ302", nameTok,
                    "Wrong number of arguments to '" + name + "': got " + std::to_string(argCount) + ", expected " + expected);
            }
        };

        auto checkMethodCall = [&](const ExprResult& base, const Token& memberTok, int argCount)
        {
            const std::string& mname = memberTok.text;
            std::string bType = ResolveTypedef(unit, base.type);

            // UI VM has no entity classes registered; entity calls in shared scripts are runtime-only
            if (m_api.classes.empty()) return;

            // Check native entity / specific class method calls
            bool isEntityLike = (bType == "entity" || m_api.classes.count(bType) > 0);
            if (!isEntityLike) return;

            // Specific native class?
            if (bType != "entity" && m_api.classes.count(bType))
            {
                const FuncSig* msig = m_api.FindClassMethod(bType, mname);
                if (!msig)
                {
                    // Check if it's a script-added field or universal entity method
                    if (!m_api.HasAnyEntityMethod(mname))
                    {
                        emitDiag(Severity::Error, "SQ205", memberTok,
                            "Native class '" + bType + "' has no method '" + mname + "' in " + VMName(m_vm) + " VM");
                    }
                    return;
                }
                if (!msig->unknownArity && (argCount < msig->minArgs || (!msig->variadic && argCount > msig->maxArgs)))
                {
                    std::string expected = msig->variadic
                        ? ("at least " + std::to_string(msig->minArgs))
                        : (msig->minArgs == msig->maxArgs
                            ? std::to_string(msig->minArgs)
                            : (std::to_string(msig->minArgs) + ".." + std::to_string(msig->maxArgs)));
                    emitDiag(Severity::Error, "SQ303", memberTok,
                        "Wrong number of arguments to '" + bType + "." + mname + "': got " + std::to_string(argCount) + ", expected " + expected);
                }
                return;
            }

            // Generic `entity` receiver: check against union of all native/script entity classes in this VM!
            auto it = m_api.allEntityMethods.find(mname);
            if (it == m_api.allEntityMethods.end())
            {
                // Allow standard Squirrel object methods & script fields
                static const std::unordered_set<std::string> kObjBuiltins = {
                    "weakref", "tostring", "getclass", "rawin", "rawget", "rawset", "IsValidInternal",
                    "useFunction", "EndSignal", "WaitSignal", "Signal"
                };
                if (kObjBuiltins.count(mname)) return;
                // Check if any class has it as a script field (like ent.useFunction)
                for (const auto& [_, ci] : m_api.classes)
                    if (ci.scriptFields.count(mname)) return;

                emitDiag(Severity::Warning, "SQ205", memberTok,
                    "Unknown entity method '" + mname + "' in " + VMName(m_vm) + " VM");
                return;
            }

            // Check arity against all overloads across all entity classes in this VM
            bool anyMatch = false;
            int bestMin = INT_MAX, bestMax = 0;
            bool anyVariadic = false;
            for (const FuncSig* msig : it->second)
            {
                if (msig->unknownArity) { anyMatch = true; break; }
                if (argCount >= msig->minArgs && (msig->variadic || argCount <= msig->maxArgs))
                {
                    anyMatch = true;
                    break;
                }
                bestMin = std::min(bestMin, msig->minArgs);
                if (msig->variadic) anyVariadic = true;
                else bestMax = std::max(bestMax, msig->maxArgs);
            }
            if (!anyMatch)
            {
                std::string expected = anyVariadic
                    ? ("at least " + std::to_string(bestMin))
                    : (bestMin == bestMax
                        ? std::to_string(bestMin)
                        : (std::to_string(bestMin) + ".." + std::to_string(bestMax)));
                emitDiag(Severity::Error, "SQ303", memberTok,
                    "Wrong number of arguments to entity method '" + mname + "': got " + std::to_string(argCount) + ", expected " + expected);
            }
        };

        auto checkMemberAccess = [&](const ExprResult& base, const Token& memberTok, bool isCall) -> std::string
        {
            const std::string& mname = memberTok.text;

            // 1. Enum member check (`ePlayerMovementEvents.BEGIN_SLIDE`)
            if (base.isEnumType)
            {
                static const std::unordered_set<std::string> kEnumBuiltins = {
                    "len", "keys", "values", "rawin", "rawget", "_count", "weakref"
                };
                if (kEnumBuiltins.count(mname)) return "int";

                bool found = false;
                if (const EnumInfo* ei = FindEnum(unit, base.symbolName))
                    found = ei->members.count(mname) > 0;
                else if (auto it = m_api.enums.find(base.symbolName); it != m_api.enums.end())
                    found = it->second.count(mname) > 0;

                if (!found)
                {
                    emitDiag(Severity::Warning, "SQ202", memberTok,
                        "Enum '" + base.symbolName + "' has no member '" + mname + "'");
                }
                return "int";
            }

            // 2. Known script struct field check (including `file.*`!)
            if (const StructInfo* si = FindStruct(unit, base.type))
            {
                auto fit = si->fields.find(mname);
                if (fit != si->fields.end())
                    return fit->second;
                static const std::unordered_set<std::string> kStructBuiltins = {
                    "weakref", "tostring", "clone", "rawin", "rawget", "rawset"
                };
                if (!kStructBuiltins.count(mname) && !unit.isUntyped)
                {
                    std::string displayName = (si->name.rfind("$", 0) == 0 && !base.symbolName.empty())
                        ? base.symbolName : si->name;
                    emitDiag(Severity::Error, base.symbolName == "file" ? "SQ203" : "SQ204", memberTok,
                        "Struct '" + displayName + "' has no field '" + mname + "'");
                }
                return "var";
            }

            // 3. Entity method return type inference
            if (isCall && (base.type == "entity" || m_api.classes.count(base.type)))
            {
                auto it = m_api.allEntityMethods.find(mname);
                if (it != m_api.allEntityMethods.end() && !it->second.empty())
                {
                    // Extract base return type
                    const std::string& rt = it->second.front()->returnType;
                    size_t sp = rt.find_first_of(" <");
                    return (sp == std::string::npos) ? rt : rt.substr(0, sp);
                }
            }

            return "var";
        };

        auto parseAnonFunction = [&](const std::string& /*retType*/) -> ExprResult
        {
            // Already consumed `function`
            std::vector<std::pair<std::string, std::string>> params;
            if (cur.Check(TokKind::LParen))
            {
                int minA, maxA; bool varA;
                ScanFuncParamList(toks, cur.pos, isType, minA, maxA, varA, &params);
            }
            // Optional capture list `: ( a, b )`
            if (cur.Match(TokKind::Colon))
            {
                if (cur.Match(TokKind::LParen))
                {
                    while (!cur.AtEnd() && !cur.Check(TokKind::RParen))
                    {
                        if (cur.Check(TokKind::Identifier))
                        {
                            Token capTok = cur.Advance();
                            if (!lookupLocal(capTok.text) && !HasGlobalOrNativeSymbol(unit, capTok.text) && !unit.isUntyped)
                                emitDiag(Severity::Error, "SQ201", capTok, "Undefined captured variable '" + capTok.text + "'");
                        }
                        else break;
                        if (!cur.Match(TokKind::Comma)) break;
                    }
                    cur.Match(TokKind::RParen);
                }
            }
            scopes.emplace_back();
            for (const auto& [pn, pt] : params)
                declareLocal(pn, pt);
            if (cur.Check(TokKind::LBrace))
                parseBlock();
            else
                parseStmt();
            scopes.pop_back();
            return { "functionref", "", false, false };
        };

        parsePrimary = [&]() -> ExprResult
        {
            const Token& t = cur.Peek();

            switch (t.kind)
            {
            case TokKind::IntLit:
            case TokKind::CharLit:
                cur.Advance();
                return { "int" };
            case TokKind::FloatLit:
                cur.Advance();
                return { "float" };
            case TokKind::StringLit:
                cur.Advance();
                return { "string" };
            case TokKind::AssetLit:
                cur.Advance();
                return { "asset" };
            case TokKind::KwTrue:
            case TokKind::KwFalse:
                cur.Advance();
                return { "bool" };
            case TokKind::KwNull:
                cur.Advance();
                return { "null" };

            // Root-table prefixed global `::Name`
            case TokKind::DoubleColon:
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier))
                {
                    Token id = cur.Advance();
                    return { resolveVarType(id.text), id.text };
                }
                return { "var" };
            }

            // `expect <Type>( expr )`
            case TokKind::KwExpect:
            {
                cur.Advance();
                std::string targetType = "var";
                size_t tEnd = cur.pos;
                if (TryScanType(toks, tEnd, isType, &targetType, /*allowUnknown=*/true))
                    cur.pos = tEnd;
                if (cur.Match(TokKind::LParen))
                {
                    if (!cur.Check(TokKind::RParen)) parseExpr(0, false);
                    cur.Match(TokKind::RParen);
                }
                return { targetType };
            }

            // Anonymous untyped function `function( ... ) { ... }`
            case TokKind::KwFunction:
            {
                cur.Advance();
                return parseAnonFunction("var");
            }

            // Anonymous class expression `class [extends Base] { ... }`
            case TokKind::KwClass:
            {
                cur.Advance();
                if (cur.Match(TokKind::KwExtends)) parsePostfix();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                return { "class" };
            }

            // `delegate proto : { ... }`
            case TokKind::KwDelegate:
            {
                cur.Advance();
                parseExpr(0, false);
                cur.Match(TokKind::Colon);
                return parsePrimary();
            }

            // Vector literal `< x, y, z >` OR `<-x, y, z>` (where `<-` was lexed as NewSlot!)
            case TokKind::Lt:
            case TokKind::NewSlot:
            {
                bool negFirst = (t.kind == TokKind::NewSlot);
                cur.Advance();
                if (negFirst)
                {
                    // Already consumed `<` and unary `-`
                    parseUnary();
                    // Continue parsing any binary operators on first component (stopping at `>` or `,`)
                    while (!cur.AtEnd() && !cur.Check(TokKind::Comma) && !cur.Check(TokKind::Gt))
                    {
                        int p = 0;
                        TokKind k = cur.Peek().kind;
                        if (k == TokKind::Star || k == TokKind::Slash || k == TokKind::Percent) p = 12;
                        else if (k == TokKind::Plus || k == TokKind::Minus) p = 11;
                        else break;
                        (void)p;
                        cur.Advance();
                        parseExpr(11, true);
                    }
                }
                else
                {
                    parseExpr(0, true);
                }
                cur.Match(TokKind::Comma);
                parseExpr(0, true);
                cur.Match(TokKind::Comma);
                parseExpr(0, true);
                if (!cur.Match(TokKind::Gt))
                    emitDiag(Severity::Error, "SQ111", cur.Peek(), "Expected '>' to close vector literal");
                return { "vector" };
            }

            // Parenthesized expression `( expr )`
            case TokKind::LParen:
            {
                cur.Advance();
                ++parenNestDepth;
                ExprResult res = parseExpr(0, false);
                --parenNestDepth;
                if (!cur.Match(TokKind::RParen))
                    emitDiag(Severity::Error, "SQ110", cur.Peek(), "Expected ')'");
                return res;
            }

            // Array literal `[ a, b, ... ]` (commas optional, `...` fill allowed in fixed-size arrays!)
            case TokKind::LBracket:
            {
                cur.Advance();
                ++parenNestDepth;
                while (!cur.AtEnd() && !cur.Check(TokKind::RBracket))
                {
                    size_t before = cur.pos;
                    if (cur.Match(TokKind::Ellipsis))
                    {
                        cur.Match(TokKind::Comma);
                        continue;
                    }
                    parseExpr(0, false);
                    cur.Match(TokKind::Comma);
                    if (cur.pos == before) break;
                }
                --parenNestDepth;
                if (!cur.Match(TokKind::RBracket))
                    emitDiag(Severity::Error, "SQ112", cur.Peek(), "Expected ']' to close array literal");
                return { "array" };
            }

            // Table literal `{ k = v, [expr] = v, "k": v, ... }` or empty struct literal `{...}`
            case TokKind::LBrace:
            {
                cur.Advance();
                if (cur.Match(TokKind::Ellipsis))
                {
                    cur.Match(TokKind::RBrace);
                    return { "var" };
                }
                while (!cur.AtEnd() && !cur.Check(TokKind::RBrace))
                {
                    if (cur.Match(TokKind::Comma) || cur.Match(TokKind::Semicolon) || cur.Match(TokKind::Ellipsis)) continue;
                    size_t before = cur.pos;
                    if (cur.Check(TokKind::LBracket))
                    {
                        cur.Advance();
                        parseExpr(0, false);
                        cur.Match(TokKind::RBracket);
                        if (cur.Match(TokKind::Assign) || cur.Match(TokKind::Colon))
                            parseExpr(0, false);
                    }
                    else if (cur.Check(TokKind::KwFunction))
                    {
                        cur.Advance();
                        if (cur.Check(TokKind::Identifier)) cur.Advance();
                        parseAnonFunction("var");
                    }
                    else if ((cur.Check(TokKind::Identifier) || cur.Check(TokKind::StringLit)) &&
                             (cur.Peek(1).kind == TokKind::Assign || cur.Peek(1).kind == TokKind::Colon))
                    {
                        cur.Advance(); // key name (do NOT flag as undefined identifier!)
                        cur.Advance(); // '=' or ':'
                        parseExpr(0, false);
                    }
                    else
                    {
                        // Shorthand / malformed key
                        parseExpr(0, false);
                        if (cur.Match(TokKind::Assign) || cur.Match(TokKind::Colon))
                            parseExpr(0, false);
                    }
                    cur.Match(TokKind::Comma);
                    if (cur.pos == before) break;
                }
                if (!cur.Match(TokKind::RBrace))
                    emitDiag(Severity::Error, "SQ113", cur.Peek(), "Expected '}' to close table literal");
                return { "table" };
            }

            // Identifier — OR typed anonymous function `<Type> function( ... ) { ... }`
            case TokKind::Identifier:
            {
                // Check for typed anonymous function expression: `void function( ... ) { ... }`
                size_t tEnd = cur.pos;
                std::string retType;
                if (TryScanType(toks, tEnd, isType, &retType, /*allowUnknown=*/false) &&
                    tEnd < toks.size() && toks[tEnd].kind == TokKind::KwFunction)
                {
                    cur.pos = tEnd + 1;
                    return parseAnonFunction(retType);
                }

                // Check for `table<K, V>` or `array<T>` constructor/cast expression
                if ((t.text == "array" || t.text == "table") && cur.Peek(1).kind == TokKind::Lt)
                {
                    size_t gEnd = cur.pos;
                    std::string gType;
                    if (TryScanType(toks, gEnd, isType, &gType, /*allowUnknown=*/false))
                    {
                        cur.pos = gEnd;
                        return { gType, t.text };
                    }
                }

                Token id = cur.Advance();

                // Check if identifier is defined!
                bool isLocal = (lookupLocal(id.text) != nullptr);
                bool isKnown = isLocal || HasGlobalOrNativeSymbol(unit, id.text);

                if (!isKnown && !unit.isUntyped)
                {
                    // Don't flag if it's a root slot creation `foo <- bar`
                    if (!cur.Check(TokKind::NewSlot))
                    {
                        emitDiag(Severity::Error, "SQ201", id,
                            "Undefined identifier '" + id.text + "' in " + VMName(m_vm) + " VM");
                    }
                }

                ExprResult res;
                res.symbolName = id.text;
                if (isLocal)
                {
                    res.type = *lookupLocal(id.text);
                }
                else if (FindEnum(unit, id.text) != nullptr || m_api.enums.count(id.text))
                {
                    res.type = id.text;
                    res.isEnumType = true;
                }
                else if (m_api.classes.count(id.text))
                {
                    res.type = id.text;
                    res.isClassType = true;
                }
                else if (FindStruct(unit, id.text) != nullptr)
                {
                    res.type = id.text;
                }
                else
                {
                    res.type = resolveVarType(id.text);
                }
                return res;
            }

            default:
                // Avoid infinite loops on unexpected tokens
                emitDiag(Severity::Error, "SQ105", t, "Unexpected token '" + t.text + "' in expression");
                cur.Advance();
                return { "var" };
            }
        };

        parsePostfix = [&]() -> ExprResult
        {
            ExprResult lhs = parsePrimary();

            for (;;)
            {
                if (cur.Check(TokKind::Dot))
                {
                    cur.Advance();
                    if (!cur.Check(TokKind::Identifier) && !cur.Check(TokKind::KwDefault) &&
                        !cur.Check(TokKind::KwIn) && !cur.Check(TokKind::KwDelete) &&
                        !cur.Check(TokKind::KwClass) && !cur.Check(TokKind::KwConstructor))
                    {
                        emitDiag(Severity::Error, "SQ114", cur.Peek(), "Expected member name after '.'");
                        break;
                    }
                    Token mem = cur.Advance();
                    bool isCall = cur.Check(TokKind::LParen);
                    std::string memberType = checkMemberAccess(lhs, mem, isCall);

                    if (isCall)
                    {
                        std::vector<ExprResult> args;
                        parseCallArgs(args);
                        checkMethodCall(lhs, mem, (int)args.size());
                        lhs = { memberType, "", false, false };
                    }
                    else
                    {
                        lhs = { memberType, mem.text, false, false };
                    }
                }
                else if (cur.Check(TokKind::LParen))
                {
                    Token callTok = cur.Prev();
                    bool isAssertCall = (lhs.symbolName == "Assert" || lhs.symbolName == "assert");
                    std::vector<ExprResult> args;
                    parseCallArgs(args, isAssertCall);
                    if (!lhs.symbolName.empty())
                    {
                        checkDirectCallArity(lhs.symbolName, callTok, (int)args.size());
                        if (const FuncSig* sig = FindFunction(unit, lhs.symbolName))
                        {
                            const std::string& rt = sig->returnType;
                            size_t sp = rt.find_first_of(" <");
                            lhs = { (sp == std::string::npos) ? rt : rt.substr(0, sp), "", false, false };
                        }
                        else if (FindStruct(unit, lhs.symbolName) != nullptr)
                        {
                            lhs = { lhs.symbolName, "", false, false };
                        }
                        else
                        {
                            lhs = { "var", "", false, false };
                        }
                    }
                    else
                    {
                        lhs = { "var", "", false, false };
                    }
                }
                else if (cur.Check(TokKind::LBracket) && !cur.Peek().precededByNewline)
                {
                    cur.Advance();
                    parseExpr(0, false);
                    if (!cur.Match(TokKind::RBracket))
                        emitDiag(Severity::Error, "SQ112", cur.Peek(), "Expected ']'");
                    lhs = { "var", "", false, false };
                }
                else if ((cur.Check(TokKind::PlusPlus) || cur.Check(TokKind::MinusMinus)) && !cur.Peek().precededByNewline)
                {
                    cur.Advance();
                    lhs.symbolName.clear();
                }
                else
                {
                    break;
                }
            }
            return lhs;
        };

        parseUnary = [&]() -> ExprResult
        {
            const Token& t = cur.Peek();
            if (t.kind == TokKind::LogNot || t.kind == TokKind::BitNot ||
                t.kind == TokKind::Minus || t.kind == TokKind::Plus ||
                t.kind == TokKind::PlusPlus || t.kind == TokKind::MinusMinus ||
                t.kind == TokKind::KwTypeof || t.kind == TokKind::KwClone ||
                t.kind == TokKind::KwDelete || t.kind == TokKind::KwThread ||
                t.kind == TokKind::KwWaitthread)
            {
                TokKind k = cur.Advance().kind;
                ExprResult inner = parseUnary();
                if (k == TokKind::KwTypeof) return { "string" };
                if (k == TokKind::LogNot) return { "bool" };
                if (k == TokKind::KwThread) return { "thread" };
                return inner;
            }
            if (t.kind == TokKind::KwDelaythread)
            {
                cur.Advance();
                if (cur.Match(TokKind::LParen))
                {
                    parseExpr(0, false);
                    cur.Match(TokKind::RParen);
                }
                parseUnary();
                return { "thread" };
            }
            if (t.kind == TokKind::KwWaitthreadsolo)
            {
                cur.Advance();
                if (cur.Check(TokKind::LParen))
                {
                    std::vector<ExprResult> args;
                    parseCallArgs(args);
                }
                else
                {
                    parseUnary();
                }
                return { "var" };
            }
            return parsePostfix();
        };

        auto getBinPrec = [](TokKind k) -> int
        {
            switch (k)
            {
            case TokKind::Assign: case TokKind::NewSlot:
            case TokKind::PlusAssign: case TokKind::MinusAssign:
            case TokKind::MulAssign: case TokKind::DivAssign: case TokKind::ModAssign:
            case TokKind::AndAssign: case TokKind::OrAssign: case TokKind::XorAssign:
            case TokKind::ShlAssign: case TokKind::ShrAssign: case TokKind::UShrAssign:
                return 1;
            case TokKind::Question: return 2;
            case TokKind::LogOr: return 3;
            case TokKind::LogAnd: return 4;
            case TokKind::BitOr: return 5;
            case TokKind::BitXor: return 6;
            case TokKind::BitAnd: return 7;
            case TokKind::Eq: case TokKind::NotEq: case TokKind::Spaceship: return 8;
            case TokKind::Lt: case TokKind::LtEq: case TokKind::Gt: case TokKind::GtEq:
            case TokKind::KwIn: case TokKind::KwInstanceof: return 9;
            case TokKind::Shl: case TokKind::Shr: case TokKind::UShr: return 10;
            case TokKind::Plus: case TokKind::Minus: return 11;
            case TokKind::Star: case TokKind::Slash: case TokKind::Percent: return 12;
            default: return -1;
            }
        };

        parseExpr = [&](int minPrec, bool stopAtGt) -> ExprResult
        {
            ExprResult lhs = parseUnary();

            for (;;)
            {
                const Token& op = cur.Peek();
                if (stopAtGt && op.kind == TokKind::Gt) break;
                int prec = getBinPrec(op.kind);
                if (prec < minPrec) break;

                // Outside parentheses/brackets, a newline before `<`, `+`, `-` starts a new statement
                if (parenNestDepth == 0 && op.precededByNewline && (op.kind == TokKind::Lt || op.kind == TokKind::Plus || op.kind == TokKind::Minus))
                    break;

                if (op.kind == TokKind::Question)
                {
                    cur.Advance();
                    ExprResult thenVal = parseExpr(0, stopAtGt);
                    if (!cur.Match(TokKind::Colon))
                        emitDiag(Severity::Error, "SQ115", cur.Peek(), "Expected ':' in ternary expression");
                    ExprResult elseVal = parseExpr(prec, stopAtGt);
                    lhs = (thenVal.type != "null" && thenVal.type != "var") ? thenVal : elseVal;
                    lhs.symbolName.clear();
                    continue;
                }

                bool rightAssoc = (prec == 1);
                TokKind opK = cur.Advance().kind;
                ExprResult rhs = parseExpr(rightAssoc ? prec : prec + 1, stopAtGt);

                if (opK == TokKind::Assign && !lhs.symbolName.empty() && lhs.type == "var" && rhs.type != "var" && rhs.type != "null")
                {
                    // Propagate inferred type for untyped locals (e.g. `local ent = CreateEntity(...)`)
                    if (const std::string* lt = lookupLocal(lhs.symbolName))
                    {
                        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
                        {
                            auto f = it->locals.find(lhs.symbolName);
                            if (f != it->locals.end()) { f->second = rhs.type; break; }
                        }
                    }
                }
                if (opK == TokKind::Eq || opK == TokKind::NotEq || opK == TokKind::Lt ||
                    opK == TokKind::LtEq || opK == TokKind::Gt || opK == TokKind::GtEq ||
                    opK == TokKind::LogAnd || opK == TokKind::LogOr || opK == TokKind::KwIn ||
                    opK == TokKind::KwInstanceof)
                {
                    lhs = { "bool" };
                }
                else if (opK != TokKind::Assign)
                {
                    lhs.symbolName.clear();
                }
            }
            return lhs;
        };

        parseBlock = [&]()
        {
            if (!cur.Match(TokKind::LBrace))
            {
                emitDiag(Severity::Error, "SQ116", cur.Peek(), "Expected '{'");
                return;
            }
            scopes.emplace_back();
            while (!cur.AtEnd() && !cur.Check(TokKind::RBrace))
            {
                size_t before = cur.pos;
                parseStmt();
                if (cur.pos == before) cur.Advance(); // guarantee progress
            }
            scopes.pop_back();
            if (!cur.Match(TokKind::RBrace))
                emitDiag(Severity::Error, "SQ117", cur.Peek(), "Expected '}'");
        };

        auto parseVarDeclTail = [&](const std::string& declType)
        {
            for (;;)
            {
                if (!cur.Check(TokKind::Identifier)) break;
                Token vTok = cur.Advance();
                std::string effType = declType;
                if (cur.Match(TokKind::Assign))
                {
                    ExprResult init = parseExpr(0, false);
                    if (effType == "var" && init.type != "var" && init.type != "null")
                        effType = init.type;
                }
                declareLocal(vTok.text, effType);
                if (!cur.Match(TokKind::Comma)) break;
            }
        };

        parseStmt = [&]()
        {
            if (cur.Match(TokKind::Semicolon)) return;
            const Token& t = cur.Peek();

            if (t.kind == TokKind::KwUntyped || t.kind == TokKind::KwGlobalizeAll || t.kind == TokKind::KwGlobalizeTyped)
            {
                cur.Advance();
                return;
            }

            if (t.kind == TokKind::LBrace)
            {
                parseBlock();
                return;
            }

            if (t.kind == TokKind::KwGlobal)
            {
                cur.Advance();
                // `global function Foo` forward decl
                if (cur.Check(TokKind::KwFunction) && cur.Peek(1).kind == TokKind::Identifier && cur.Peek(2).kind != TokKind::LParen && cur.Peek(2).kind != TokKind::DoubleColon)
                {
                    cur.Advance(); cur.Advance();
                    return;
                }
                parseStmt();
                return;
            }

            // `struct ...` (skip body in Pass 2 since Pass 1 already indexed fields, but check default value exprs? Keep clean & fast!)
            if (t.kind == TokKind::KwStruct)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                if (cur.Check(TokKind::Identifier) && !cur.Peek().precededByNewline) cur.Advance();
                return;
            }

            // `enum ...`
            if (t.kind == TokKind::KwEnum)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                return;
            }

            // `typedef Alias Target`
            if (t.kind == TokKind::KwTypedef)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                size_t tEnd = cur.pos;
                if (TryScanType(toks, tEnd, isType, nullptr, true)) cur.pos = tEnd;
                return;
            }

            // `class Name ...`
            if (t.kind == TokKind::KwClass)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Match(TokKind::KwExtends) && cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                return;
            }

            // `const [Type] Name = expr`
            if (t.kind == TokKind::KwConst)
            {
                cur.Advance();
                size_t tEnd = cur.pos;
                std::string cType = "var";
                if (TryScanType(toks, tEnd, isType, &cType, true) && tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                {
                    cur.pos = tEnd;
                }
                if (cur.Check(TokKind::Identifier))
                {
                    Token nm = cur.Advance();
                    declareLocal(nm.text, cType);
                }
                if (cur.Match(TokKind::Assign))
                    parseExpr(0, false);
                return;
            }

            // `local name [= expr], ...`
            if (t.kind == TokKind::KwLocal)
            {
                cur.Advance();
                parseVarDeclTail("var");
                return;
            }

            // Untyped function definition `function [Class::]Name( ... ) { ... }`
            if (t.kind == TokKind::KwFunction)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier))
                {
                    cur.Advance();
                    if (cur.Match(TokKind::DoubleColon) && (cur.Check(TokKind::Identifier) || cur.Check(TokKind::KwConstructor)))
                        cur.Advance();
                }
                parseAnonFunction("var");
                return;
            }

            // Control flow
            if (t.kind == TokKind::KwIf)
            {
                cur.Advance();
                if (cur.Match(TokKind::LParen)) { parseExpr(0, false); cur.Match(TokKind::RParen); }
                parseStmt();
                if (cur.Match(TokKind::KwElse)) parseStmt();
                return;
            }
            if (t.kind == TokKind::KwWhile)
            {
                cur.Advance();
                if (cur.Match(TokKind::LParen)) { parseExpr(0, false); cur.Match(TokKind::RParen); }
                parseStmt();
                return;
            }
            if (t.kind == TokKind::KwDo)
            {
                cur.Advance();
                parseStmt();
                if (cur.Match(TokKind::KwWhile) && cur.Match(TokKind::LParen))
                {
                    parseExpr(0, false);
                    cur.Match(TokKind::RParen);
                }
                return;
            }
            if (t.kind == TokKind::KwFor)
            {
                cur.Advance();
                scopes.emplace_back();
                if (cur.Match(TokKind::LParen))
                {
                    if (!cur.Check(TokKind::Semicolon))
                    {
                        // Init: `local i = 0` or `int i = 0` or `expr`
                        if (cur.Match(TokKind::KwLocal))
                        {
                            parseVarDeclTail("var");
                        }
                        else
                        {
                            size_t tEnd = cur.pos;
                            std::string dType;
                            if (TryScanType(toks, tEnd, isType, &dType, false) && tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                            {
                                cur.pos = tEnd;
                                parseVarDeclTail(dType);
                            }
                            else
                            {
                                parseExpr(0, false);
                                while (cur.Match(TokKind::Comma)) parseExpr(0, false);
                            }
                        }
                    }
                    cur.Match(TokKind::Semicolon);
                    if (!cur.Check(TokKind::Semicolon)) parseExpr(0, false);
                    cur.Match(TokKind::Semicolon);
                    if (!cur.Check(TokKind::RParen))
                    {
                        parseExpr(0, false);
                        while (cur.Match(TokKind::Comma)) parseExpr(0, false);
                    }
                    cur.Match(TokKind::RParen);
                }
                parseStmt();
                scopes.pop_back();
                return;
            }
            if (t.kind == TokKind::KwForeach)
            {
                cur.Advance();
                scopes.emplace_back();
                if (cur.Match(TokKind::LParen))
                {
                    auto readForeachVar = [&]()
                    {
                        size_t tEnd = cur.pos;
                        std::string vType = "var";
                        if (TryScanType(toks, tEnd, isType, &vType, true) && tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                        {
                            cur.pos = tEnd;
                            declareLocal(cur.Advance().text, vType);
                        }
                        else if (cur.Check(TokKind::Identifier))
                        {
                            declareLocal(cur.Advance().text, "var");
                        }
                    };
                    readForeachVar();
                    if (cur.Match(TokKind::Comma)) readForeachVar();
                    cur.Match(TokKind::KwIn);
                    parseExpr(0, false);
                    cur.Match(TokKind::RParen);
                }
                parseStmt();
                scopes.pop_back();
                return;
            }
            if (t.kind == TokKind::KwSwitch)
            {
                cur.Advance();
                if (cur.Match(TokKind::LParen)) { parseExpr(0, false); cur.Match(TokKind::RParen); }
                if (cur.Match(TokKind::LBrace))
                {
                    scopes.emplace_back();
                    while (!cur.AtEnd() && !cur.Check(TokKind::RBrace))
                    {
                        if (cur.Match(TokKind::KwCase))
                        {
                            parseExpr(0, false);
                            cur.Match(TokKind::Colon);
                        }
                        else if (cur.Match(TokKind::KwDefault))
                        {
                            cur.Match(TokKind::Colon);
                        }
                        else
                        {
                            size_t before = cur.pos;
                            parseStmt();
                            if (cur.pos == before) cur.Advance();
                        }
                    }
                    scopes.pop_back();
                    cur.Match(TokKind::RBrace);
                }
                return;
            }
            if (t.kind == TokKind::KwTry)
            {
                cur.Advance();
                parseStmt();
                if (cur.Match(TokKind::KwCatch))
                {
                    scopes.emplace_back();
                    if (cur.Match(TokKind::LParen))
                    {
                        if (cur.Check(TokKind::Identifier))
                            declareLocal(cur.Advance().text, "var");
                        cur.Match(TokKind::RParen);
                    }
                    parseStmt();
                    scopes.pop_back();
                }
                return;
            }
            if (t.kind == TokKind::KwReturn || t.kind == TokKind::KwYield || t.kind == TokKind::KwThrow || t.kind == TokKind::KwWait)
            {
                cur.Advance();
                if (!cur.AtEnd() && !cur.Check(TokKind::Semicolon) && !cur.Check(TokKind::RBrace) && !cur.Peek().precededByNewline)
                {
                    parseExpr(0, false);
                }
                cur.Match(TokKind::Semicolon);
                return;
            }
            if (t.kind == TokKind::KwBreak || t.kind == TokKind::KwContinue || t.kind == TokKind::KwUnreachable)
            {
                cur.Advance();
                cur.Match(TokKind::Semicolon);
                return;
            }

            // Typed function definition OR typed variable declaration:
            // `<Type> function Name( ... ) { ... }`
            // `<Type> name [= expr], ...`
            size_t tEnd = cur.pos;
            std::string declType;
            if (TryScanType(toks, tEnd, isType, &declType, /*allowUnknown=*/false))
            {
                if (tEnd < toks.size() && toks[tEnd].kind == TokKind::KwFunction &&
                    tEnd + 1 < toks.size() && toks[tEnd + 1].kind == TokKind::Identifier)
                {
                    cur.pos = tEnd + 2; // skip `function Name`
                    parseAnonFunction(declType);
                    return;
                }
                if (tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier && !toks[tEnd].precededByNewline)
                {
                    cur.pos = tEnd;
                    parseVarDeclTail(declType);
                    cur.Match(TokKind::Semicolon);
                    return;
                }
            }

            // Fallback for unregistered native/external struct local declarations: `SomeNativeType varName`
            // (Two adjacent identifiers on the same line is never a valid expression in Squirrel!)
            if (cur.Check(TokKind::Identifier) && cur.Peek(1).kind == TokKind::Identifier && !cur.Peek(1).precededByNewline)
            {
                std::string guessType = cur.Advance().text;
                parseVarDeclTail(guessType);
                cur.Match(TokKind::Semicolon);
                return;
            }

            // Expression statement
            parseExpr(0, false);
            cur.Match(TokKind::Semicolon);
        };

        // Top-level parse loop for Pass 2
        while (!cur.AtEnd())
        {
            size_t before = cur.pos;
            parseStmt();
            if (cur.pos == before) cur.Advance();
        }
    }

    // =========================================================================
    // Project Compiler Driver for a single VM
    // =========================================================================
    CompileStats VMCompiler::CompileProject(
        const std::string& platformDir,
        const std::vector<std::string>& levelNames,
        const std::vector<std::string>& extraScripts,
        bool devMode,
        std::vector<Diagnostic>& diagnostics)
    {
        auto t0 = std::chrono::steady_clock::now();
        CompileStats stats;

        RsonEnv env;
        env.vm = m_vm;
        env.dev = devMode;
        env.mp = (m_vm != VMKind::UI);
        env.sp = false;
        env.pc = true;

        std::string vscriptsRoot = platformDir + "/scripts/vscripts";
        std::string mainRson = vscriptsRoot + "/scripts.rson";

        std::vector<std::string> scriptList;
        ParseRsonScriptList(mainRson, env, scriptList, diagnostics);

        // Append requested level scripts
        if (m_vm != VMKind::UI)
        {
            for (const std::string& lvl : levelNames)
            {
                RsonEnv lvlEnv = env;
                lvlEnv.mapName = lvl;
                std::string lvlRson = platformDir + "/scripts/levels/" + lvl + ".rson";
                if (fs::exists(lvlRson))
                {
                    ParseRsonScriptList(lvlRson, lvlEnv, scriptList, diagnostics);
                }
                else
                {
                    diagnostics.push_back({ Severity::Error, "SQ014", m_vm, lvlRson, 1, 1,
                        "Level RSON file not found: " + lvlRson });
                }
            }
        }

        // Load, preprocess, and lex every active script file
        m_units.clear();
        m_units.reserve(scriptList.size());

        for (const std::string& rel : scriptList)
        {
            std::string fullPath = vscriptsRoot + "/" + rel;
            std::ifstream ifs(fullPath, std::ios::binary);
            if (!ifs.is_open())
            {
                diagnostics.push_back({ Severity::Error, "SQ013", m_vm, rel, 1, 1,
                    "Script file listed in RSON not found: " + fullPath });
                continue;
            }
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string pre = PreprocessSquirrel(ss.str(), rel, env, diagnostics);

            ScriptUnit unit;
            unit.relPath = rel;
            unit.fullPath = fullPath;
            unit.tokens = LexSquirrel(pre, rel, m_vm, diagnostics);
            m_units.push_back(std::move(unit));
        }

        // Load any --extra-script files (absolute or relative paths)
        for (const std::string& extraPath : extraScripts)
        {
            std::ifstream ifs(extraPath, std::ios::binary);
            if (!ifs.is_open())
            {
                diagnostics.push_back({ Severity::Error, "SQ013", m_vm, extraPath, 1, 1,
                    "Extra script file not found: " + extraPath });
                continue;
            }
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string pre = PreprocessSquirrel(ss.str(), extraPath, env, diagnostics);
            ScriptUnit unit;
            unit.relPath = extraPath;
            unit.fullPath = extraPath;
            unit.tokens = LexSquirrel(pre, extraPath, m_vm, diagnostics);
            m_units.push_back(std::move(unit));
        }

        // Pass 1: Index all symbols across all units in this VM
        for (auto& unit : m_units)
            IndexUnitPass1(unit, diagnostics);

        // Rebuild entity method index after script-registered class methods/fields
        m_api.RebuildEntityMethodIndex();

        // Verify all `global function Foo` forward declarations have definitions
        for (const auto& unit : m_units)
        {
            for (const auto& [fnName, fnLine] : unit.declaredGlobalFuncs)
            {
                if (unit.fileFuncs.find(fnName) == unit.fileFuncs.end() &&
                    m_globalFuncs.find(fnName) == m_globalFuncs.end())
                {
                    diagnostics.push_back({ Severity::Error, "SQ206", m_vm, unit.relPath, fnLine, 1,
                        "Declared 'global function " + fnName + "' has no definition" });
                }
            }
        }

        // Pass 2: Full parse + semantic checks across all units
        for (auto& unit : m_units)
            CheckUnitPass2(unit, devMode, diagnostics);

        auto t1 = std::chrono::steady_clock::now();
        stats.filesCompiled = (int)m_units.size();
        stats.globalFuncs = (int)m_globalFuncs.size();
        stats.globalStructs = (int)m_globalStructs.size();
        stats.globalEnums = (int)m_globalEnums.size();
        stats.globalConsts = (int)m_globalConsts.size();
        stats.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

        for (const auto& d : diagnostics)
        {
            if (d.vm != m_vm) continue;
            if (d.severity == Severity::Error) ++stats.errors;
            else if (d.severity == Severity::Warning) ++stats.warnings;
        }
        return stats;
    }
}
