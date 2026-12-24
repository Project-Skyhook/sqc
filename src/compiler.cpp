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
                "entity", "var", "table", "array", "structdef",
                "functionref", "thread", "userdata"
            };
            return kBuiltins.count(s) > 0;
        }

        bool IsCastBuiltin(const std::string& s)
        {
            return s == "int" || s == "float" || s == "string" || s == "bool" || s == "asset" || s == "entity";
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

        std::string JoinTypeTokens(const std::vector<Token>& toks, size_t start, size_t end)
        {
            std::string out;
            for (size_t k = start; k < end && k < toks.size(); ++k)
            {
                if (!out.empty())
                {
                    char prev = out.back();
                    char next = toks[k].text.empty() ? ' ' : toks[k].text.front();
                    bool needSpace = (std::isalnum((unsigned char)prev) || prev == '_' || prev == '>' || prev == ')' || prev == ',' || prev == ']') &&
                                     (std::isalnum((unsigned char)next) || next == '_');
                    if (needSpace) out.push_back(' ');
                }
                out += toks[k].text;
            }
            return out;
        }

        // Non-destructive Respawn Squirrel type parser:
        // Matches: [const] BaseType [ < Type, ... > ] [ functionref ( ... ) ] [ ornull ] [ & ] [ [N] ]
        // Preserves complete generic/ornull/functionref structure into TypeRef!
        bool TryScanType(
            const std::vector<Token>& toks,
            size_t& idx,
            const std::function<bool(const std::string&)>& isTypeName,
            TypeRef* outType = nullptr,
            bool allowUnknownIdentAsType = false)
        {
            size_t startPos = idx;
            size_t p = idx;
            auto peek = [&](size_t off = 0) -> const Token&
            {
                return (p + off < toks.size()) ? toks[p + off] : toks.back();
            };

            // Optional leading `const`
            if (peek().kind == TokKind::KwConst)
            {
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
                if (outType) *outType = TypeRef::Parse(JoinTypeTokens(toks, startPos, p));
                idx = p;
                return true;
            }

            if (peek().kind == TokKind::KwStructdef)
            {
                ++p;
                if (peek().kind == TokKind::KwOrnull) ++p;
                if (outType) *outType = TypeRef::Parse(JoinTypeTokens(toks, startPos, p));
                idx = p;
                return true;
            }

            if (peek().kind != TokKind::Identifier)
                return false;

            const std::string& base = peek().text;
            if (!isTypeName(base) && !allowUnknownIdentAsType)
                return false;

            ++p;

            // Optional generic arguments `< ... >` (only for array, table, Obfuscate, asset)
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
                        return false;
                    }
                    ++p;
                }
                if (angleDepth > 0) return false;
            }

            // Optional `&` reference, `ornull`, and fixed-size array brackets `[ expr ]` in any order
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
                    continue;
                }
                break;
            }

            // Optional `functionref( ... )` suffix (e.g. `void functionref( entity )`, `entity ornull functionref( ... )`)
            if (peek().kind == TokKind::KwFunctionref)
            {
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
                }
            }

            if (outType) *outType = TypeRef::Parse(JoinTypeTokens(toks, startPos, p));
            idx = p;
            return true;
        }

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

        // Parse parameter list `( ... )` extracting arity AND full parameter TypeRefs!
        void ScanFuncParamList(
            const std::vector<Token>& toks,
            size_t& idx,
            const std::function<bool(const std::string&)>& isTypeName,
            int& minArgs,
            int& maxArgs,
            bool& variadic,
            std::vector<ParamInfo>* outParams = nullptr)
        {
            minArgs = 0; maxArgs = 0; variadic = false;
            if (outParams) outParams->clear();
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

                size_t pStart = idx;
                TypeRef pType = TypeRef::Var();
                std::string pName;
                bool hasDefault = false;

                size_t typeEnd = idx;
                TypeRef scannedType;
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
                if (outParams)
                    outParams->push_back({ pName, pType, hasDefault });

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

    bool VMCompiler::IsEnumTypeName(const ScriptUnit& unit, const std::string& name) const
    {
        return unit.fileEnums.count(name) || m_globalEnums.count(name) || m_api.enums.count(name);
    }

    TypeRef VMCompiler::ResolveType(const ScriptUnit& unit, const TypeRef& in) const
    {
        TypeRef cur = in;
        for (int i = 0; i < 8; ++i)
        {
            const TypeRef* alias = nullptr;
            if (auto it = unit.fileTypedefs.find(cur.base); it != unit.fileTypedefs.end()) alias = &it->second;
            else if (auto it2 = m_globalTypedefs.find(cur.base); it2 != m_globalTypedefs.end()) alias = &it2->second;
            if (!alias) break;
            bool wasOrnull = cur.isOrnull;
            cur = *alias;
            if (wasOrnull) cur.isOrnull = true;
        }
        return cur;
    }

    AssignCheck VMCompiler::CheckAssignable(const ScriptUnit& unit, const TypeRef& expIn, const TypeRef& actIn) const
    {
        TypeRef exp = ResolveType(unit, expIn);
        TypeRef act = ResolveType(unit, actIn);

        // `void` expression can never be used as a value
        if (act.IsVoid() && !exp.IsVoid())
            return AssignCheck::VoidValue;

        // `var` accepts or converts to anything (dynamic escape hatch)
        if (exp.IsVar() || act.IsVar())
            return AssignCheck::Ok;

        // Unwrap Obfuscate<T> transparently when matching T
        if (exp.base == "Obfuscate" && !exp.elemType.empty() && act.base != "Obfuscate")
            return CheckAssignable(unit, TypeRef::Parse(exp.elemType), act);
        if (act.base == "Obfuscate" && !act.elemType.empty() && exp.base != "Obfuscate")
            return CheckAssignable(unit, exp, TypeRef::Parse(act.elemType));

        // `null` literal check
        if (act.IsNull())
        {
            // In Respawn Squirrel, `ornull`, `void` (e.g. `const void IN_SET = null`),
            // `entity` / native classes, `array`, `table`, and `functionref` are reference types that accept `null`
            if (exp.isOrnull || exp.IsNull() || exp.IsVoid() ||
                exp.base == "entity" || m_api.classes.count(exp.base) > 0 ||
                exp.base == "array" || exp.base == "table" ||
                exp.isFuncRef || exp.base == "functionref")
                return AssignCheck::Ok;
            return AssignCheck::OrnullMismatch;
        }

        // Nullable `T ornull` cannot be assigned to non-nullable `T` without `expect T(...)`,
        // EXCEPT `entity` / native classes which are inherently nullable in Respawn Squirrel.
        if (act.isOrnull && !exp.isOrnull)
        {
            bool bothEntity = (exp.base == "entity" || m_api.classes.count(exp.base) > 0) &&
                              (act.base == "entity" || m_api.classes.count(act.base) > 0);
            if (!bothEntity)
                return AssignCheck::OrnullMismatch;
        }

        // `functionref` compatibility
        if (exp.isFuncRef || exp.base == "functionref")
        {
            if (act.isFuncRef || act.base == "functionref" || act.base == "closure")
                return AssignCheck::Ok;
            return AssignCheck::TypeMismatch;
        }
        if (act.isFuncRef || act.base == "functionref")
        {
            return (exp.isFuncRef || exp.base == "functionref") ? AssignCheck::Ok : AssignCheck::TypeMismatch;
        }

        // Enum <-> int <-> SettingsAssetGUID compatibility
        bool expIsInt = (exp.base == "int" || exp.base == "SettingsAssetGUID" || IsEnumTypeName(unit, exp.base));
        bool actIsInt = (act.base == "int" || act.base == "SettingsAssetGUID" || IsEnumTypeName(unit, act.base));
        if (expIsInt && actIsInt)
            return AssignCheck::Ok;

        // `asset` implicitly converts to `string` in Respawn Squirrel
        if (exp.base == "string" && act.base == "asset")
            return AssignCheck::Ok;

        // Respawn Squirrel allows implicit numeric conversion between `int` and `float`
        // (e.g. `DebugDrawLine(..., rgb.x, ...)`, `RandomInt(rgb.x)`, `SetHealth(float)`).
        if ((exp.base == "float" || expIsInt) && (act.base == "float" || actIsInt))
            return AssignCheck::Ok;

        // Struct initializer literal `{ field = val, ... }` assigned to a known struct
        if (act.base == "table" && FindStruct(unit, exp.base) != nullptr)
            return AssignCheck::Ok;

        // Entity & native class hierarchy
        bool expIsEnt = (exp.base == "entity" || m_api.classes.count(exp.base) > 0);
        bool actIsEnt = (act.base == "entity" || m_api.classes.count(act.base) > 0);
        if (expIsEnt && actIsEnt)
        {
            if (exp.base == "entity" || act.base == "entity" ||
                m_api.IsClassDerivedFrom(act.base, exp.base) ||
                m_api.IsClassDerivedFrom(exp.base, act.base))
                return AssignCheck::Ok;
            return AssignCheck::TypeMismatch;
        }

        // Generic containers: array<T>
        if (exp.base == "array" && act.base == "array")
        {
            if (exp.elemType.empty() || exp.elemType == "var" || act.elemType.empty() || act.elemType == "var")
                return AssignCheck::Ok;
            return CheckAssignable(unit, TypeRef::Parse(exp.elemType), TypeRef::Parse(act.elemType));
        }

        // Generic containers: table<K, V>
        if (exp.base == "table" && act.base == "table")
        {
            // Bare untyped `table` (e.g. a heterogeneous `{ a = 1, b = false }` literal)
            // cannot be assigned to a typed `table<K, V>` in Respawn Squirrel.
            bool expTyped = !exp.keyType.empty() || !exp.valType.empty();
            bool actBare  = act.keyType.empty() && act.valType.empty();
            if (expTyped && actBare)
                return AssignCheck::TypeMismatch;

            if (!exp.keyType.empty() && exp.keyType != "var" && !act.keyType.empty() && act.keyType != "var")
            {
                auto kc = CheckAssignable(unit, TypeRef::Parse(exp.keyType), TypeRef::Parse(act.keyType));
                if (kc != AssignCheck::Ok) return kc;
            }
            if (!exp.valType.empty() && exp.valType != "var" && !act.valType.empty() && act.valType != "var")
            {
                auto vc = CheckAssignable(unit, TypeRef::Parse(exp.valType), TypeRef::Parse(act.valType));
                if (vc != AssignCheck::Ok) return vc;
            }
            return AssignCheck::Ok;
        }

        // `structdef` accepts any struct
        if (exp.base == "structdef" && FindStruct(unit, act.base) != nullptr)
            return AssignCheck::Ok;

        // Exact base type match
        if (exp.base == act.base)
            return AssignCheck::Ok;

        return AssignCheck::TypeMismatch;
    }

    const StructInfo* VMCompiler::FindStruct(const ScriptUnit& unit, const std::string& name) const
    {
        TypeRef r = ResolveType(unit, TypeRef::Simple(name));
        if (auto it = unit.fileStructs.find(r.base); it != unit.fileStructs.end()) return &it->second;
        if (auto it = m_globalStructs.find(r.base); it != m_globalStructs.end()) return &it->second;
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
                        si.fields[fname] = TypeRef::Simple(nested.name);
                        unit.fileStructs[nested.name] = std::move(nested);
                    }
                    continue;
                }

                // Typed struct field: `<Type> fieldName [ = defaultExpr ]`
                size_t tEnd = i;
                TypeRef fType;
                if (TryScanType(toks, tEnd, isType, &fType, /*allowUnknown=*/true) &&
                    tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                {
                    std::string fName = toks[tEnd].text;
                    si.fields[fName] = fType;
                    i = tEnd + 1;

                    while (i < toks.size() && toks[i].kind != TokKind::RBrace && toks[i].kind != TokKind::Eof)
                    {
                        if (toks[i].kind == TokKind::Semicolon || toks[i].kind == TokKind::Comma) { ++i; break; }
                        if (toks[i].kind == TokKind::Assign)
                        {
                            ++i;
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

                if (toks[i].kind == TokKind::LBrace) { SkipBraceBlock(toks, i); continue; }
                ++i;
            }
            if (i < toks.size() && toks[i].kind == TokKind::RBrace) ++i;
        };

        auto scanClassRegistrationBody = [&](size_t bodyStart, size_t bodyEnd)
        {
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
                        msig.parsedReturnType = TypeRef::Var();
                        msig.definedFile = unit.relPath;
                        msig.definedLine = toks[k + 3].line;
                        size_t pIdx = k + 4;
                        if (mname == "WaitSignal" || mname == "EndSignal" || mname == "Signal")
                        {
                            msig.minArgs = 1;
                            msig.maxArgs = INT_MAX;
                            msig.variadic = true;
                            msig.skipParamTypes = true;
                        }
                        else if (pIdx < bodyEnd && toks[pIdx].kind == TokKind::LParen)
                            ScanFuncParamList(toks, pIdx, isType, msig.minArgs, msig.maxArgs, msig.variadic, &msig.params);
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
                        FuncSig msig;
                        msig.name = fname;
                        msig.returnType = "var";
                        msig.parsedReturnType = TypeRef::Var();
                        msig.variadic = true;
                        msig.unknownArity = true;
                        msig.skipParamTypes = true;
                        msig.maxArgs = INT_MAX;
                        if (cls.methods.find(fname) == cls.methods.end())
                            cls.methods[fname] = std::move(msig);
                    }
                }
            }
        };

        auto guessConstLiteralType = [&](size_t exprStart) -> TypeRef
        {
            if (exprStart >= toks.size()) return TypeRef::Var();
            size_t k = exprStart;
            if (toks[k].kind == TokKind::Minus || toks[k].kind == TokKind::Plus) ++k;
            if (k >= toks.size()) return TypeRef::Var();
            switch (toks[k].kind)
            {
            case TokKind::IntLit:
            case TokKind::CharLit:
                // Only infer int if next token isn't float arithmetic
                if (k + 1 < toks.size() && (toks[k + 1].kind == TokKind::Slash || toks[k + 1].kind == TokKind::Star))
                    return TypeRef::Var();
                return TypeRef::Simple("int");
            case TokKind::FloatLit:
                return TypeRef::Simple("float");
            case TokKind::StringLit:
                return TypeRef::Simple("string");
            case TokKind::AssetLit:
                return TypeRef::Simple("asset");
            case TokKind::KwTrue:
            case TokKind::KwFalse:
                return TypeRef::Simple("bool");
            default:
                return TypeRef::Var();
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
                        msig.parsedReturnType = TypeRef::Var();
                        msig.definedFile = unit.relPath;
                        msig.definedLine = fnLine;
                        if (i < toks.size() && toks[i].kind == TokKind::LParen)
                            ScanFuncParamList(toks, i, isType, msig.minArgs, msig.maxArgs, msig.variadic, &msig.params);
                        cls.methods[mname] = std::move(msig);
                        if (i < toks.size() && toks[i].kind == TokKind::LBrace) SkipBraceBlock(toks, i);
                        continue;
                    }

                    if (isGlobal && (i >= toks.size() || toks[i].kind != TokKind::LParen))
                    {
                        unit.declaredGlobalFuncs[fnName] = fnLine;
                        continue;
                    }

                    FuncSig sig;
                    sig.name = fnName;
                    sig.returnType = "var";
                    sig.parsedReturnType = TypeRef::Var();
                    sig.definedFile = unit.relPath;
                    sig.definedLine = fnLine;
                    if (i < toks.size() && toks[i].kind == TokKind::LParen)
                        ScanFuncParamList(toks, i, isType, sig.minArgs, sig.maxArgs, sig.variadic, &sig.params);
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
                        unit.fileVars[varName] = TypeRef::Simple(sType);
                        if (isGlobal)
                        {
                            m_globalStructs[sType] = std::move(si);
                            m_globalVars[varName] = TypeRef::Simple(sType);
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
                    TypeRef target = TypeRef::Var();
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

            // `const [Type | struct { ... }] Name = expr`
            if (toks[i].kind == TokKind::KwConst)
            {
                ++i;
                TypeRef cType = TypeRef::Var();
                std::string cName;
                if (i < toks.size() && toks[i].kind == TokKind::KwStruct)
                {
                    ++i;
                    if (i < toks.size() && toks[i].kind == TokKind::LBrace)
                    {
                        StructInfo si;
                        si.name = "$anon_" + std::to_string(++m_anonStructCounter);
                        si.isGlobal = isGlobal;
                        si.definedFile = unit.relPath;
                        si.definedLine = toks[i].line;
                        parseStructBody(si, parseStructBody);
                        cType = TypeRef::Simple(si.name);
                        unit.fileStructs[si.name] = si;
                        if (isGlobal) m_globalStructs[si.name] = std::move(si);
                    }
                    if (i < toks.size() && toks[i].kind == TokKind::Identifier)
                    {
                        cName = toks[i].text;
                        ++i;
                    }
                }
                else
                {
                    size_t tEnd = i;
                    TypeRef scanned;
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
                }

                if (i < toks.size() && toks[i].kind == TokKind::Assign)
                {
                    ++i;
                    if (cType.IsVar())
                        cType = guessConstLiteralType(i);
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
                if (!cName.empty())
                {
                    unit.fileConsts[cName] = cType;
                    if (isGlobal) m_globalConsts[cName] = cType;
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
                    unit.fileVars[cname] = TypeRef::Simple("class");
                    if (isGlobal) m_globalVars[cname] = TypeRef::Simple("class");
                    if (i < toks.size() && toks[i].kind == TokKind::KwExtends) { ++i; if (i < toks.size()) ++i; }
                    if (i < toks.size() && toks[i].kind == TokKind::LBrace) SkipBraceBlock(toks, i);
                    continue;
                }
            }

            // Typed function OR typed top-level variable declaration
            size_t tEnd = i;
            TypeRef retType;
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
                    sig.returnType = unit.isUntyped ? "var" : retType.ToString();
                    sig.parsedReturnType = unit.isUntyped ? TypeRef::Var() : retType;
                    sig.skipParamTypes = unit.isUntyped;
                    sig.definedFile = unit.relPath;
                    sig.definedLine = fnLine;
                    if (i < toks.size() && toks[i].kind == TokKind::LParen)
                        ScanFuncParamList(toks, i, isType, sig.minArgs, sig.maxArgs, sig.variadic, &sig.params);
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
                    // Resolve any file-local typedefs inside signature before exporting globally
                    sig.parsedReturnType = ResolveType(unit, sig.parsedReturnType);
                    for (auto& pi : sig.params)
                        pi.type = ResolveType(unit, pi.type);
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

            if (toks[i].kind == TokKind::KwLocal && i + 1 < toks.size() && toks[i + 1].kind == TokKind::Identifier)
            {
                unit.fileVars[toks[i + 1].text] = TypeRef::Var();
                i += 2;
                continue;
            }
            if (isGlobal && toks[i].kind == TokKind::Identifier)
            {
                std::string vName = toks[i].text;
                unit.fileVars[vName] = TypeRef::Var();
                m_globalVars[vName] = TypeRef::Var();
                ++i;
                continue;
            }
            if (toks[i].kind == TokKind::Identifier && i + 1 < toks.size() && toks[i + 1].kind == TokKind::NewSlot)
            {
                unit.fileVars[toks[i].text] = TypeRef::Var();
                m_globalVars[toks[i].text] = TypeRef::Var();
                i += 2;
                continue;
            }

            if (toks[i].kind == TokKind::LBrace) { SkipBraceBlock(toks, i); continue; }
            ++i;
        }
    }

    // =========================================================================
    // Pass 2: Full Recursive-Descent Parser + Semantic & Type Checker
    // =========================================================================
    namespace
    {
        struct ExprResult
        {
            TypeRef type = TypeRef::Var();
            std::string symbolName; // non-empty if expression is a bare identifier
            bool isEnumType = false;
            bool isClassType = false;
        };

        struct Scope
        {
            std::unordered_map<std::string, TypeRef> locals;
            // Tracks whether a local was explicitly typed (`int x`) vs inferred (`local x = 1`)
            std::unordered_set<std::string> explicitlyTyped;
        };
    }

    void VMCompiler::CheckUnitPass2(ScriptUnit& unit, bool devMode, std::vector<Diagnostic>& diagnostics)
    {
        const auto& toks = unit.tokens;
        TokenCursor cur{ toks, 0 };
        std::vector<Scope> scopes;
        std::vector<TypeRef> funcRetStack;
        int errorCountForFile = 0;
        int parenNestDepth = 0;
        int assertSuppressDepth = 0;
        constexpr int kMaxErrorsPerFile = 40;

        auto emitDiag = [&](Severity sev, const char* code, const Token& tok, const std::string& msg)
        {
            if (assertSuppressDepth > 0 && code[2] >= '2')
                return;
            if (sev == Severity::Error && ++errorCountForFile > kMaxErrorsPerFile)
                return;
            diagnostics.push_back({ sev, code, m_vm, unit.relPath, tok.line, tok.col, msg });
        };

        auto emitTypeCheck = [&](const Token& tok, const TypeRef& expected, const TypeRef& actual,
                                 const char* mismatchCode, const std::string& context)
        {
            // Note: even in `untyped` files, Respawn Squirrel enforces type checks whenever
            // the target has an explicit type annotation (untyped variables/params have type `var`,
            // which CheckAssignable already accepts).
            AssignCheck chk = CheckAssignable(unit, expected, actual);
            if (chk == AssignCheck::Ok) return;
            if (chk == AssignCheck::VoidValue)
            {
                emitDiag(Severity::Error, "SQ403", tok,
                    "Cannot use 'void' expression as a value in " + context);
            }
            else if (chk == AssignCheck::OrnullMismatch)
            {
                emitDiag(Severity::Error, "SQ408", tok,
                    "Cannot pass/assign nullable '" + actual.ToString() + "' to non-nullable '" +
                    expected.ToString() + "' in " + context);
            }
            else
            {
                emitDiag(Severity::Error, mismatchCode, tok,
                    "Type mismatch in " + context + ": got '" + actual.ToString() +
                    "', expected '" + expected.ToString() + "'");
            }
        };

        auto isType = [&](const std::string& s) -> bool { return IsKnownTypeName(unit, s); };

        auto lookupLocal = [&](const std::string& name) -> const TypeRef*
        {
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
            {
                auto found = it->locals.find(name);
                if (found != it->locals.end()) return &found->second;
            }
            return nullptr;
        };

        auto isLocalExplicitlyTyped = [&](const std::string& name) -> bool
        {
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
            {
                if (it->locals.count(name))
                    return it->explicitlyTyped.count(name) > 0;
            }
            return false;
        };

        auto declareLocal = [&](const std::string& name, const TypeRef& type, bool explicitType = false)
        {
            if (!scopes.empty())
            {
                scopes.back().locals[name] = type;
                if (explicitType && !type.IsVar())
                    scopes.back().explicitlyTyped.insert(name);
            }
        };

        auto resolveVarType = [&](const std::string& name) -> TypeRef
        {
            if (const TypeRef* lt = lookupLocal(name)) return *lt;
            if (auto it = unit.fileVars.find(name); it != unit.fileVars.end()) return it->second;
            if (auto it = unit.fileConsts.find(name); it != unit.fileConsts.end()) return it->second;
            if (auto it = m_globalVars.find(name); it != m_globalVars.end()) return it->second;
            if (auto it = m_globalConsts.find(name); it != m_globalConsts.end()) return it->second;
            if (auto it = m_api.constants.find(name); it != m_api.constants.end()) return TypeRef::Parse(it->second);
            if (auto it = m_api.rootGlobals.find(name); it != m_api.rootGlobals.end())
            {
                if (it->second == "table" || it->second == "array" || it->second == "string" || it->second == "int" || it->second == "float")
                    return TypeRef::Simple(it->second);
            }
            return TypeRef::Var();
        };

        auto isNumeric = [&](const TypeRef& t) -> bool
        {
            TypeRef r = ResolveType(unit, t);
            return r.base == "int" || r.base == "float" || r.base == "SettingsAssetGUID" || IsEnumTypeName(unit, r.base);
        };

        auto isIntLike = [&](const TypeRef& t) -> bool
        {
            TypeRef r = ResolveType(unit, t);
            return r.base == "int" || r.base == "SettingsAssetGUID" || IsEnumTypeName(unit, r.base);
        };

        // Forward declarations
        std::function<void()> parseStmt;
        std::function<void()> parseBlock;
        std::function<ExprResult(int, bool)> parseExpr;
        std::function<ExprResult()> parseUnary;
        std::function<ExprResult()> parsePostfix;
        std::function<ExprResult()> parsePrimary;

        auto parseCallArgs = [&](std::vector<ExprResult>& argTypes, std::vector<Token>& argToks, bool isAssertCall = false)
        {
            cur.Match(TokKind::LParen);
            ++parenNestDepth;
            if (isAssertCall && !devMode) ++assertSuppressDepth;
            while (!cur.AtEnd() && !cur.Check(TokKind::RParen))
            {
                argToks.push_back(cur.Peek());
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

        auto checkCallArgTypes = [&](const FuncSig& sig, const std::string& displayName,
                                     const std::vector<ExprResult>& args, const std::vector<Token>& argToks)
        {
            if (unit.isUntyped || sig.skipParamTypes || sig.unknownArity) return;
            size_t count = std::min(args.size(), sig.params.size());
            for (size_t k = 0; k < count; ++k)
            {
                const ParamInfo& pi = sig.params[k];
                const Token& tok = (k < argToks.size()) ? argToks[k] : cur.Prev();
                std::string ctx = "argument " + std::to_string(k + 1) +
                    (pi.name.empty() ? "" : (" ('" + pi.name + "')")) + " of '" + displayName + "'";
                emitTypeCheck(tok, pi.type, args[k].type, "SQ402", ctx);
            }
            // Still verify trailing variadic arguments are not `void`
            for (size_t k = count; k < args.size(); ++k)
            {
                if (args[k].type.IsVoid())
                {
                    const Token& tok = (k < argToks.size()) ? argToks[k] : cur.Prev();
                    emitDiag(Severity::Error, "SQ403", tok,
                        "Cannot pass 'void' expression as argument " + std::to_string(k + 1) + " of '" + displayName + "'");
                }
            }
        };

        auto checkDirectCall = [&](const std::string& name, const Token& nameTok,
                                   const std::vector<ExprResult>& args, const std::vector<Token>& argToks)
        {
            if (IsCastBuiltin(name)) return;
            if (lookupLocal(name) != nullptr) return;
            if (FindStruct(unit, name) != nullptr || m_api.classes.count(name)) return;
            if (unit.fileVars.count(name) || m_globalVars.count(name)) return;

            const FuncSig* sig = FindFunction(unit, name);
            if (!sig) return;

            int argCount = (int)args.size();
            if (!sig->unknownArity && (argCount < sig->minArgs || (!sig->variadic && argCount > sig->maxArgs)))
            {
                std::string expected = sig->variadic
                    ? ("at least " + std::to_string(sig->minArgs))
                    : (sig->minArgs == sig->maxArgs
                        ? std::to_string(sig->minArgs)
                        : (std::to_string(sig->minArgs) + ".." + std::to_string(sig->maxArgs)));
                emitDiag(Severity::Error, sig->isNative ? "SQ301" : "SQ302", nameTok,
                    "Wrong number of arguments to '" + name + "': got " + std::to_string(argCount) + ", expected " + expected);
                return;
            }
            checkCallArgTypes(*sig, name, args, argToks);
        };

        auto checkMethodCall = [&](const ExprResult& base, const Token& memberTok,
                                   const std::vector<ExprResult>& args, const std::vector<Token>& argToks) -> TypeRef
        {
            const std::string& mname = memberTok.text;
            TypeRef bResolved = ResolveType(unit, base.type);
            const std::string& bType = bResolved.base;
            int argCount = (int)args.size();

            // 1. Built-in container/primitive delegate methods (with return & arg type inference!)
            if (bType == "array")
            {
                TypeRef elemT = bResolved.elemType.empty() ? TypeRef::Var() : TypeRef::Parse(bResolved.elemType);
                if (mname == "len") return TypeRef::Simple("int");
                if (mname == "isEmpty") return TypeRef::Simple("bool");
                if (mname == "pop" || mname == "top" || mname == "getrandom") return elemT;
                if (mname == "slice" || mname == "clone" || mname == "filter" || mname == "reverse") return bResolved;
                if (mname == "append" || mname == "push" || mname == "removebyvalue" || mname == "fastremovebyvalue")
                {
                    if (!args.empty())
                        emitTypeCheck(argToks[0], elemT, args[0].type, "SQ402", "argument 1 of 'array." + mname + "'");
                    return TypeRef::Simple("void");
                }
                if (mname == "insert")
                {
                    if (args.size() >= 1)
                        emitTypeCheck(argToks[0], TypeRef::Simple("int"), args[0].type, "SQ402", "index argument of 'array.insert'");
                    if (args.size() >= 2)
                        emitTypeCheck(argToks[1], elemT, args[1].type, "SQ402", "value argument of 'array.insert'");
                    return TypeRef::Simple("void");
                }
                if (mname == "contains")
                {
                    if (!args.empty())
                        emitTypeCheck(argToks[0], elemT, args[0].type, "SQ402", "argument 1 of 'array.contains'");
                    return TypeRef::Simple("bool");
                }
                if (mname == "find")
                {
                    if (!args.empty())
                        emitTypeCheck(argToks[0], elemT, args[0].type, "SQ402", "argument 1 of 'array.find'");
                    return TypeRef::Simple("int");
                }
                if (mname == "remove" || mname == "fastremove")
                {
                    if (!args.empty())
                        emitTypeCheck(argToks[0], TypeRef::Simple("int"), args[0].type, "SQ402", "index argument of 'array." + mname + "'");
                    return elemT;
                }
                if (mname == "resize")
                {
                    if (!args.empty())
                        emitTypeCheck(argToks[0], TypeRef::Simple("int"), args[0].type, "SQ402", "size argument of 'array.resize'");
                    return TypeRef::Simple("void");
                }
                if (mname == "clear" || mname == "sort" || mname == "randomize" || mname == "extend")
                    return TypeRef::Simple("void");
                return TypeRef::Var();
            }
            if (bType == "string")
            {
                if (mname == "len" || mname == "tointeger" || mname == "find") return TypeRef::Simple("int");
                if (mname == "tofloat") return TypeRef::Simple("float");
                if (mname == "tolower" || mname == "toupper" || mname == "slice" || mname == "tostring" ||
                    mname == "strip" || mname == "lstrip" || mname == "rstrip") return TypeRef::Simple("string");
                if (mname == "split") return TypeRef::ArrayOf("string");
                return TypeRef::Var();
            }
            if (bType == "table")
            {
                if (mname == "len") return TypeRef::Simple("int");
                if (mname == "rawin") return TypeRef::Simple("bool");
                if (mname == "keys") return TypeRef::ArrayOf(bResolved.keyType.empty() ? "var" : bResolved.keyType);
                if (mname == "values") return TypeRef::ArrayOf(bResolved.valType.empty() ? "var" : bResolved.valType);
                return TypeRef::Var();
            }
            if (bType == "vector")
            {
                if (mname == "Length" || mname == "LengthSqr" || mname == "Length2D" || mname == "Length2DSqr" || mname == "Dot")
                    return TypeRef::Simple("float");
                if (mname == "Norm" || mname == "Cross") return TypeRef::Simple("vector");
                if (mname == "tostring") return TypeRef::Simple("string");
                return TypeRef::Var();
            }
            if (bType == "int" || bType == "float")
            {
                if (mname == "tofloat") return TypeRef::Simple("float");
                if (mname == "tointeger") return TypeRef::Simple("int");
                if (mname == "tostring" || mname == "tochar") return TypeRef::Simple("string");
                return TypeRef::Var();
            }

            // 2. Native entity / class method calls
            if (m_api.classes.empty()) return TypeRef::Var();
            bool isEntityLike = (bType == "entity" || m_api.classes.count(bType) > 0);
            if (!isEntityLike) return TypeRef::Var();

            if (bType != "entity" && m_api.classes.count(bType))
            {
                const FuncSig* msig = m_api.FindClassMethod(bType, mname);
                if (!msig)
                {
                    if (!m_api.HasAnyEntityMethod(mname))
                    {
                        emitDiag(Severity::Error, "SQ205", memberTok,
                            "Native class '" + bType + "' has no method '" + mname + "' in " + VMName(m_vm) + " VM");
                    }
                    return TypeRef::Var();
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
                else
                {
                    checkCallArgTypes(*msig, bType + "." + mname, args, argToks);
                }
                return msig->parsedReturnType;
            }

            // Generic `entity` receiver: check union of all entity classes in this VM
            auto it = m_api.allEntityMethods.find(mname);
            if (it == m_api.allEntityMethods.end())
            {
                static const std::unordered_set<std::string> kObjBuiltins = {
                    "weakref", "tostring", "getclass", "rawin", "rawget", "rawset", "IsValidInternal",
                    "useFunction", "EndSignal", "WaitSignal", "Signal"
                };
                if (kObjBuiltins.count(mname)) return TypeRef::Var();
                for (const auto& [_, ci] : m_api.classes)
                    if (ci.scriptFields.count(mname)) return TypeRef::Var();

                emitDiag(Severity::Warning, "SQ205", memberTok,
                    "Unknown entity method '" + mname + "' in " + VMName(m_vm) + " VM");
                return TypeRef::Var();
            }

            // Check arity and parameter types across matching overloads
            std::vector<const FuncSig*> arityMatches;
            int bestMin = INT_MAX, bestMax = 0;
            bool anyVariadic = false;
            for (const FuncSig* msig : it->second)
            {
                if (msig->unknownArity || (argCount >= msig->minArgs && (msig->variadic || argCount <= msig->maxArgs)))
                {
                    arityMatches.push_back(msig);
                }
                else
                {
                    bestMin = std::min(bestMin, msig->minArgs);
                    if (msig->variadic) anyVariadic = true;
                    else bestMax = std::max(bestMax, msig->maxArgs);
                }
            }
            if (arityMatches.empty())
            {
                std::string expected = anyVariadic
                    ? ("at least " + std::to_string(bestMin))
                    : (bestMin == bestMax
                        ? std::to_string(bestMin)
                        : (std::to_string(bestMin) + ".." + std::to_string(bestMax)));
                emitDiag(Severity::Error, "SQ303", memberTok,
                    "Wrong number of arguments to entity method '" + mname + "': got " + std::to_string(argCount) + ", expected " + expected);
                return it->second.front()->parsedReturnType;
            }

            // Type-check arguments if every matching overload disagrees (for single overload, emit exact diagnostic!)
            if (!unit.isUntyped)
            {
                if (arityMatches.size() == 1)
                {
                    checkCallArgTypes(*arityMatches[0], "entity." + mname, args, argToks);
                }
                else
                {
                    // Multi-class overload: pass if ANY overload accepts all argument types
                    bool anyTypeOk = false;
                    for (const FuncSig* msig : arityMatches)
                    {
                        if (msig->skipParamTypes || msig->unknownArity) { anyTypeOk = true; break; }
                        bool ok = true;
                        size_t cnt = std::min(args.size(), msig->params.size());
                        for (size_t k = 0; k < cnt; ++k)
                        {
                            if (CheckAssignable(unit, msig->params[k].type, args[k].type) != AssignCheck::Ok)
                            { ok = false; break; }
                        }
                        if (ok) { anyTypeOk = true; break; }
                    }
                    if (!anyTypeOk)
                        checkCallArgTypes(*arityMatches[0], "entity." + mname, args, argToks);
                }
            }

            // Return type: if all matching overloads agree on return type, return it; otherwise var
            TypeRef ret = arityMatches[0]->parsedReturnType;
            for (size_t j = 1; j < arityMatches.size(); ++j)
            {
                if (arityMatches[j]->parsedReturnType.ToString() != ret.ToString())
                {
                    // If only nullability differs, preserve ornull
                    if (arityMatches[j]->parsedReturnType.base == ret.base)
                        ret.isOrnull = ret.isOrnull || arityMatches[j]->parsedReturnType.isOrnull;
                    else
                        return TypeRef::Var();
                }
            }
            return ret;
        };

        auto checkMemberAccess = [&](const ExprResult& base, const Token& memberTok, bool isCall) -> TypeRef
        {
            const std::string& mname = memberTok.text;

            // 1. Enum member check (`ePlayerMovementEvents.BEGIN_SLIDE`)
            if (base.isEnumType)
            {
                static const std::unordered_set<std::string> kEnumBuiltins = {
                    "len", "keys", "values", "rawin", "rawget", "_count", "weakref"
                };
                if (kEnumBuiltins.count(mname)) return TypeRef::Simple("int");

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
                return TypeRef::Simple(base.symbolName);
            }

            // 2. Vector `.x` / `.y` / `.z` component access
            TypeRef bResolved = ResolveType(unit, base.type);
            if (!isCall && bResolved.base == "vector")
            {
                if (mname == "x" || mname == "y" || mname == "z")
                    return TypeRef::Simple("float");
            }

            // 2b. Built-in delegate method validation for array & string (exact r5apex.exe tables)
            if (isCall && (bResolved.base == "array" || bResolved.base == "string"))
            {
                auto bit = m_api.builtinMethods.find(bResolved.base);
                if (bit != m_api.builtinMethods.end() && bit->second.count(mname) == 0 && !unit.isUntyped)
                {
                    emitDiag(Severity::Error, "SQ205", memberTok,
                        "Built-in type '" + bResolved.base + "' has no method '" + mname + "'");
                }
                return TypeRef::Var();
            }

            // 3. Known script struct field check (including `file.*`!)
            if (const StructInfo* si = FindStruct(unit, bResolved.base))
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
                return TypeRef::Var();
            }

            return TypeRef::Var();
        };

        auto parseAnonFunction = [&](const TypeRef& retType) -> ExprResult
        {
            std::vector<ParamInfo> params;
            if (cur.Check(TokKind::LParen))
            {
                int minA, maxA; bool varA;
                ScanFuncParamList(toks, cur.pos, isType, minA, maxA, varA, &params);
            }
            if (cur.Match(TokKind::Colon))
            {
                if (cur.Match(TokKind::LParen))
                {
                    while (!cur.AtEnd() && !cur.Check(TokKind::RParen))
                    {
                        if (cur.Check(TokKind::Identifier))
                        {
                            Token capTok = cur.Advance();
                            if (!lookupLocal(capTok.text) && !HasGlobalOrNativeSymbol(unit, capTok.text))
                                emitDiag(Severity::Error, "SQ201", capTok, "Undefined captured variable '" + capTok.text + "'");
                        }
                        else break;
                        if (!cur.Match(TokKind::Comma)) break;
                    }
                    cur.Match(TokKind::RParen);
                }
            }
            scopes.emplace_back();
            funcRetStack.push_back(retType);
            for (const auto& pi : params)
            {
                if (!pi.name.empty())
                    declareLocal(pi.name, pi.type, !pi.type.IsVar());
            }
            if (cur.Check(TokKind::LBrace))
                parseBlock();
            else
                parseStmt();
            funcRetStack.pop_back();
            scopes.pop_back();
            return { TypeRef::Simple("functionref"), "", false, false };
        };

        parsePrimary = [&]() -> ExprResult
        {
            const Token& t = cur.Peek();

            switch (t.kind)
            {
            case TokKind::IntLit:
            case TokKind::CharLit:
                cur.Advance();
                return { TypeRef::Simple("int") };
            case TokKind::FloatLit:
                cur.Advance();
                return { TypeRef::Simple("float") };
            case TokKind::StringLit:
                cur.Advance();
                return { TypeRef::Simple("string") };
            case TokKind::AssetLit:
                cur.Advance();
                return { TypeRef::Simple("asset") };
            case TokKind::KwTrue:
            case TokKind::KwFalse:
                cur.Advance();
                return { TypeRef::Simple("bool") };
            case TokKind::KwNull:
                cur.Advance();
                return { TypeRef::Simple("null") };

            case TokKind::DoubleColon:
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier))
                {
                    Token id = cur.Advance();
                    return { resolveVarType(id.text), id.text };
                }
                return { TypeRef::Var() };
            }

            // `expect <Type>( expr )` as an expression returns `<Type>` without mutating variable's scope type
            case TokKind::KwExpect:
            {
                cur.Advance();
                TypeRef targetType = TypeRef::Var();
                size_t tEnd = cur.pos;
                if (TryScanType(toks, tEnd, isType, &targetType, /*allowUnknown=*/true))
                    cur.pos = tEnd;
                if (cur.Match(TokKind::LParen))
                {
                    if (!cur.Check(TokKind::RParen))
                        parseExpr(0, false);
                    cur.Match(TokKind::RParen);
                }
                return { targetType };
            }

            case TokKind::KwFunction:
            {
                cur.Advance();
                return parseAnonFunction(TypeRef::Var());
            }

            case TokKind::KwClass:
            {
                cur.Advance();
                if (cur.Match(TokKind::KwExtends)) parsePostfix();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                return { TypeRef::Simple("class") };
            }

            case TokKind::KwDelegate:
            {
                cur.Advance();
                parseExpr(0, false);
                cur.Match(TokKind::Colon);
                return parsePrimary();
            }

            // Vector literal `< x, y, z >` OR `<-x, y, z>`
            case TokKind::Lt:
            case TokKind::NewSlot:
            {
                bool negFirst = (t.kind == TokKind::NewSlot);
                cur.Advance();
                if (negFirst)
                {
                    parseUnary();
                    while (!cur.AtEnd() && !cur.Check(TokKind::Comma) && !cur.Check(TokKind::Gt))
                    {
                        TokKind k = cur.Peek().kind;
                        if (k != TokKind::Star && k != TokKind::Slash && k != TokKind::Percent &&
                            k != TokKind::Plus && k != TokKind::Minus)
                            break;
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
                return { TypeRef::Simple("vector") };
            }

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

            // Array literal `[ a, b, ... ]` with element type inference!
            case TokKind::LBracket:
            {
                cur.Advance();
                ++parenNestDepth;
                TypeRef commonElem = TypeRef::Var();
                bool hasElem = false;
                bool mixed = false;
                while (!cur.AtEnd() && !cur.Check(TokKind::RBracket))
                {
                    size_t before = cur.pos;
                    if (cur.Match(TokKind::Ellipsis))
                    {
                        mixed = true;
                        cur.Match(TokKind::Comma);
                        continue;
                    }
                    ExprResult el = parseExpr(0, false);
                    if (!mixed)
                    {
                        if (!hasElem)
                        {
                            commonElem = el.type;
                            hasElem = true;
                        }
                        else if (commonElem.IsNull() && !el.type.IsNull())
                        {
                            commonElem = el.type;
                            commonElem.isOrnull = true;
                        }
                        else if (el.type.IsNull())
                        {
                            commonElem.isOrnull = true;
                        }
                        else if (CheckAssignable(unit, commonElem, el.type) == AssignCheck::Ok)
                        {
                            // keep commonElem
                        }
                        else if (CheckAssignable(unit, el.type, commonElem) == AssignCheck::Ok)
                        {
                            commonElem = el.type;
                        }
                        else
                        {
                            mixed = true;
                            commonElem = TypeRef::Var();
                        }
                    }
                    cur.Match(TokKind::Comma);
                    if (cur.pos == before) break;
                }
                --parenNestDepth;
                if (!cur.Match(TokKind::RBracket))
                    emitDiag(Severity::Error, "SQ112", cur.Peek(), "Expected ']' to close array literal");
                return { TypeRef::ArrayOf(mixed || !hasElem || commonElem.IsNull() ? "var" : commonElem.ToString()) };
            }

            // Table literal `{ k = v, ... }` or empty struct literal `{...}`
            // Respawn Squirrel infers `table<K, V>` for homogeneous literals and empty `{}`,
            // but collapses heterogeneous literals (mixed key or value types) to bare `table`.
            case TokKind::LBrace:
            {
                cur.Advance();
                if (cur.Match(TokKind::Ellipsis))
                {
                    cur.Match(TokKind::RBrace);
                    return { TypeRef::Var() };
                }
                TypeRef commonKey = TypeRef::Var();
                TypeRef commonVal = TypeRef::Var();
                bool hasEntry = false;
                bool mixedKey = false;
                bool mixedVal = false;
                auto mergeType = [&](TypeRef& common, bool& mixed, const TypeRef& incoming)
                {
                    if (mixed) return;
                    if (!hasEntry)
                    {
                        common = incoming;
                        return;
                    }
                    if (common.IsVar() || incoming.IsVar())
                    {
                        common = TypeRef::Var();
                        return;
                    }
                    if (common.IsNull() && !incoming.IsNull())
                    {
                        common = incoming;
                        common.isOrnull = true;
                    }
                    else if (incoming.IsNull())
                    {
                        common.isOrnull = true;
                    }
                    else if (CheckAssignable(unit, common, incoming) == AssignCheck::Ok)
                    {
                        // keep common
                    }
                    else if (CheckAssignable(unit, incoming, common) == AssignCheck::Ok)
                    {
                        common = incoming;
                    }
                    else
                    {
                        mixed = true;
                    }
                };
                while (!cur.AtEnd() && !cur.Check(TokKind::RBrace))
                {
                    if (cur.Match(TokKind::Comma) || cur.Match(TokKind::Semicolon) || cur.Match(TokKind::Ellipsis)) continue;
                    size_t before = cur.pos;
                    TypeRef kType = TypeRef::Simple("string");
                    TypeRef vType = TypeRef::Var();
                    if (cur.Check(TokKind::LBracket))
                    {
                        cur.Advance();
                        kType = parseExpr(0, false).type;
                        cur.Match(TokKind::RBracket);
                        if (cur.Match(TokKind::Assign) || cur.Match(TokKind::Colon))
                            vType = parseExpr(0, false).type;
                    }
                    else if (cur.Check(TokKind::KwFunction))
                    {
                        cur.Advance();
                        if (cur.Check(TokKind::Identifier)) cur.Advance();
                        vType = parseAnonFunction(TypeRef::Var()).type;
                    }
                    else if ((cur.Check(TokKind::Identifier) || cur.Check(TokKind::StringLit)) &&
                             (cur.Peek(1).kind == TokKind::Assign || cur.Peek(1).kind == TokKind::Colon))
                    {
                        cur.Advance();
                        cur.Advance();
                        vType = parseExpr(0, false).type;
                    }
                    else
                    {
                        vType = parseExpr(0, false).type;
                        if (cur.Match(TokKind::Assign) || cur.Match(TokKind::Colon))
                        {
                            kType = vType;
                            vType = parseExpr(0, false).type;
                        }
                    }
                    mergeType(commonKey, mixedKey, kType);
                    mergeType(commonVal, mixedVal, vType);
                    hasEntry = true;
                    cur.Match(TokKind::Comma);
                    if (cur.pos == before) break;
                }
                if (!cur.Match(TokKind::RBrace))
                    emitDiag(Severity::Error, "SQ113", cur.Peek(), "Expected '}' to close table literal");
                if (!hasEntry)
                    return { TypeRef::TableOf("var", "var") };
                if (mixedKey || mixedVal || commonKey.IsNull() || commonVal.IsNull())
                    return { TypeRef::Simple("table") };
                return { TypeRef::TableOf(commonKey.ToString(), commonVal.ToString()) };
            }

            // Identifier — OR typed anonymous function `<Type> function(...) { ... }`
            case TokKind::Identifier:
            {
                size_t tEnd = cur.pos;
                TypeRef retType;
                if (TryScanType(toks, tEnd, isType, &retType, /*allowUnknown=*/false) &&
                    tEnd < toks.size() && toks[tEnd].kind == TokKind::KwFunction)
                {
                    cur.pos = tEnd + 1;
                    return parseAnonFunction(retType);
                }

                if ((t.text == "array" || t.text == "table") && cur.Peek(1).kind == TokKind::Lt)
                {
                    size_t gEnd = cur.pos;
                    TypeRef gType;
                    if (TryScanType(toks, gEnd, isType, &gType, /*allowUnknown=*/false))
                    {
                        cur.pos = gEnd;
                        return { gType, t.text };
                    }
                }

                Token id = cur.Advance();

                bool isLocal = (lookupLocal(id.text) != nullptr);
                bool isKnown = isLocal || HasGlobalOrNativeSymbol(unit, id.text);

                if (!isKnown)
                {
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
                    // An enum type itself (e.g. `eWeaponFireMode` passed to GetWeaponSettingEnum) is a `table` at runtime
                    res.type = TypeRef::Simple("table");
                    res.isEnumType = true;
                }
                else if (m_api.classes.count(id.text))
                {
                    res.type = TypeRef::Simple(id.text);
                    res.isClassType = true;
                }
                else if (FindStruct(unit, id.text) != nullptr)
                {
                    res.type = TypeRef::Simple(id.text);
                }
                else if (FindFunction(unit, id.text) != nullptr &&
                         !unit.fileVars.count(id.text) && !m_globalVars.count(id.text) &&
                         !unit.fileConsts.count(id.text) && !m_globalConsts.count(id.text))
                {
                    res.type = TypeRef::Simple("functionref");
                }
                else
                {
                    res.type = resolveVarType(id.text);
                }
                return res;
            }

            default:
                emitDiag(Severity::Error, "SQ105", t, "Unexpected token '" + t.text + "' in expression");
                cur.Advance();
                return { TypeRef::Var() };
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
                    TypeRef memberType = checkMemberAccess(lhs, mem, isCall);

                    if (isCall)
                    {
                        std::vector<ExprResult> args;
                        std::vector<Token> argToks;
                        parseCallArgs(args, argToks);
                        TypeRef retT = checkMethodCall(lhs, mem, args, argToks);
                        if (retT.IsVar())
                        {
                            TypeRef resolvedMem = ResolveType(unit, memberType);
                            if (resolvedMem.isFuncRef)
                                retT = resolvedMem.funcRetType.empty() ? TypeRef::Var() : TypeRef::Parse(resolvedMem.funcRetType);
                            else
                                retT = memberType;
                        }
                        lhs = { retT, "", false, false };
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
                    std::vector<Token> argToks;
                    parseCallArgs(args, argToks, isAssertCall);
                    if (!lhs.symbolName.empty())
                    {
                        if (IsCastBuiltin(lhs.symbolName))
                        {
                            lhs = { TypeRef::Simple(lhs.symbolName), "", false, false };
                        }
                        else if (lhs.symbolName == "min" || lhs.symbolName == "max" || lhs.symbolName == "clamp")
                        {
                            checkDirectCall(lhs.symbolName, callTok, args, argToks);
                            bool allInt = !args.empty();
                            for (const auto& a : args)
                            {
                                if (!isIntLike(a.type)) { allInt = false; break; }
                            }
                            lhs = { TypeRef::Simple(allInt ? "int" : "float"), "", false, false };
                        }
                        else
                        {
                            checkDirectCall(lhs.symbolName, callTok, args, argToks);
                            if (const FuncSig* sig = FindFunction(unit, lhs.symbolName))
                            {
                                lhs = { sig->parsedReturnType, "", false, false };
                            }
                            else if (FindStruct(unit, lhs.symbolName) != nullptr)
                            {
                                lhs = { TypeRef::Simple(lhs.symbolName), "", false, false };
                            }
                            else if (lhs.type.isFuncRef && !lhs.type.funcRetType.empty())
                            {
                                lhs = { TypeRef::Parse(lhs.type.funcRetType), "", false, false };
                            }
                            else
                            {
                                lhs = { TypeRef::Var(), "", false, false };
                            }
                        }
                    }
                    else if (lhs.type.isFuncRef && !lhs.type.funcRetType.empty())
                    {
                        lhs = { TypeRef::Parse(lhs.type.funcRetType), "", false, false };
                    }
                    else
                    {
                        lhs = { TypeRef::Var(), "", false, false };
                    }
                }
                else if (cur.Check(TokKind::LBracket) && !cur.Peek().precededByNewline)
                {
                    cur.Advance();
                    Token idxTok = cur.Peek();
                    ExprResult idxExpr = parseExpr(0, false);
                    if (!cur.Match(TokKind::RBracket))
                        emitDiag(Severity::Error, "SQ112", cur.Peek(), "Expected ']'");

                    TypeRef cType = ResolveType(unit, lhs.type);
                    TypeRef elemRes = TypeRef::Var();
                    if (cType.base == "array")
                    {
                        if (!unit.isUntyped && !idxExpr.type.IsVar() && !isIntLike(idxExpr.type))
                        {
                            emitDiag(Severity::Error, "SQ407", idxTok,
                                "Array index must be 'int', got '" + idxExpr.type.ToString() + "'");
                        }
                        elemRes = cType.elemType.empty() ? TypeRef::Var() : TypeRef::Parse(cType.elemType);
                    }
                    else if (cType.base == "table")
                    {
                        if (!unit.isUntyped && !cType.keyType.empty() && cType.keyType != "var")
                        {
                            emitTypeCheck(idxTok, TypeRef::Parse(cType.keyType), idxExpr.type, "SQ407", "table index");
                        }
                        elemRes = cType.valType.empty() ? TypeRef::Var() : TypeRef::Parse(cType.valType);
                    }
                    else if (cType.base == "string")
                    {
                        if (!unit.isUntyped && !idxExpr.type.IsVar() && !isIntLike(idxExpr.type))
                        {
                            emitDiag(Severity::Error, "SQ407", idxTok,
                                "String index must be 'int', got '" + idxExpr.type.ToString() + "'");
                        }
                        elemRes = TypeRef::Simple("int");
                    }
                    else if (cType.base == "vector")
                    {
                        if (!unit.isUntyped && !idxExpr.type.IsVar() && !isIntLike(idxExpr.type))
                        {
                            emitDiag(Severity::Error, "SQ407", idxTok,
                                "Vector index must be 'int', got '" + idxExpr.type.ToString() + "'");
                        }
                        elemRes = TypeRef::Simple("float");
                    }
                    lhs = { elemRes, "", false, false };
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
                // Respawn Squirrel compiler optimization: `!!x` cancels out and yields `x`'s original type!
                if (k == TokKind::LogNot && cur.Check(TokKind::LogNot))
                {
                    cur.Advance();
                    return parseUnary();
                }
                ExprResult inner = parseUnary();
                if (k == TokKind::KwTypeof) return { TypeRef::Simple("string") };
                if (k == TokKind::LogNot) return { TypeRef::Simple("bool") };
                if (k == TokKind::KwThread) return { TypeRef::Simple("thread") };
                if (k == TokKind::BitNot)
                {
                    if (!unit.isUntyped && !inner.type.IsVar() && !isIntLike(inner.type))
                    {
                        emitDiag(Severity::Error, "SQ406", t,
                            "Bitwise '~' requires 'int', got '" + inner.type.ToString() + "'");
                    }
                    return { TypeRef::Simple("int") };
                }
                if (k == TokKind::Minus || k == TokKind::Plus)
                {
                    TypeRef r = ResolveType(unit, inner.type);
                    if (!unit.isUntyped && !r.IsVar() && !isNumeric(r) && r.base != "vector")
                    {
                        emitDiag(Severity::Error, "SQ406", t,
                            "Unary '" + t.text + "' cannot be applied to '" + inner.type.ToString() + "'");
                    }
                    return inner;
                }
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
                return { TypeRef::Simple("thread") };
            }
            if (t.kind == TokKind::KwWaitthreadsolo)
            {
                cur.Advance();
                if (cur.Check(TokKind::LParen))
                {
                    std::vector<ExprResult> args;
                    std::vector<Token> argToks;
                    parseCallArgs(args, argToks);
                }
                else
                {
                    parseUnary();
                }
                return { TypeRef::Var() };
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

                if (parenNestDepth == 0 && op.precededByNewline && (op.kind == TokKind::Lt || op.kind == TokKind::Plus || op.kind == TokKind::Minus))
                    break;

                if (op.kind == TokKind::Question)
                {
                    cur.Advance();
                    ExprResult thenVal = parseExpr(0, stopAtGt);
                    if (!cur.Match(TokKind::Colon))
                        emitDiag(Severity::Error, "SQ115", cur.Peek(), "Expected ':' in ternary expression");
                    ExprResult elseVal = parseExpr(prec, stopAtGt);

                    TypeRef resT = TypeRef::Var();
                    if (thenVal.type.IsNull() && !elseVal.type.IsNull())
                    {
                        resT = elseVal.type;
                        if (!resT.IsVar()) resT.isOrnull = true;
                    }
                    else if (elseVal.type.IsNull() && !thenVal.type.IsNull())
                    {
                        resT = thenVal.type;
                        if (!resT.IsVar()) resT.isOrnull = true;
                    }
                    else if (CheckAssignable(unit, thenVal.type, elseVal.type) == AssignCheck::Ok)
                    {
                        resT = thenVal.type;
                    }
                    else if (CheckAssignable(unit, elseVal.type, thenVal.type) == AssignCheck::Ok)
                    {
                        resT = elseVal.type;
                    }
                    lhs = { resT, "", false, false };
                    continue;
                }

                bool rightAssoc = (prec == 1);
                Token opTok = cur.Advance();
                TokKind opK = opTok.kind;
                ExprResult rhs = parseExpr(rightAssoc ? prec : prec + 1, stopAtGt);

                if (opK == TokKind::Assign)
                {
                    if (!lhs.symbolName.empty() && lhs.type.IsVar() && !rhs.type.IsVar() && !rhs.type.IsNull())
                    {
                        // Propagate inferred type for untyped `local` variables
                        if (lookupLocal(lhs.symbolName) != nullptr && !isLocalExplicitlyTyped(lhs.symbolName))
                        {
                            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
                            {
                                auto f = it->locals.find(lhs.symbolName);
                                if (f != it->locals.end()) { f->second = rhs.type; break; }
                            }
                        }
                    }
                    else if (!lhs.type.IsVar())
                    {
                        // Only enforce strict assignment if lhs is NOT an untyped inferred local
                        bool skipUntypedLocal = !lhs.symbolName.empty() && lookupLocal(lhs.symbolName) != nullptr && !isLocalExplicitlyTyped(lhs.symbolName);
                        if (!skipUntypedLocal)
                        {
                            std::string ctx = lhs.symbolName.empty() ? "assignment" : ("assignment to '" + lhs.symbolName + "'");
                            emitTypeCheck(opTok, lhs.type, rhs.type, "SQ401", ctx);
                        }
                    }
                    continue;
                }

                if (opK == TokKind::NewSlot)
                {
                    lhs.symbolName.clear();
                    continue;
                }

                // Comparison & logical operators
                if (opK == TokKind::Eq || opK == TokKind::NotEq || opK == TokKind::Lt ||
                    opK == TokKind::LtEq || opK == TokKind::Gt || opK == TokKind::GtEq ||
                    opK == TokKind::LogAnd || opK == TokKind::LogOr || opK == TokKind::KwIn ||
                    opK == TokKind::KwInstanceof)
                {
                    lhs = { TypeRef::Simple("bool") };
                    continue;
                }
                if (opK == TokKind::Spaceship)
                {
                    lhs = { TypeRef::Simple("int") };
                    continue;
                }

                // Arithmetic & Bitwise operators (both plain and compound assignment)
                TypeRef lt = ResolveType(unit, lhs.type);
                TypeRef rt = ResolveType(unit, rhs.type);
                bool eitherVar = lt.IsVar() || rt.IsVar();

                if (opK == TokKind::Plus || opK == TokKind::PlusAssign)
                {
                    if (lt.base == "string" || rt.base == "string")
                    {
                        if (opK == TokKind::PlusAssign && !lt.IsVar() && lt.base != "string" && !unit.isUntyped)
                            emitDiag(Severity::Error, "SQ401", opTok, "Cannot append string to '" + lhs.type.ToString() + "'");
                        lhs = { TypeRef::Simple("string") };
                    }
                    else if (lt.base == "vector" && rt.base == "vector")
                    {
                        lhs = { TypeRef::Simple("vector") };
                    }
                    else if (isNumeric(lt) && isNumeric(rt))
                    {
                        TypeRef res = (lt.base == "float" || rt.base == "float") ? TypeRef::Simple("float") : TypeRef::Simple("int");
                        if (opK == TokKind::PlusAssign && lt.base == "int" && rt.base == "float" && !unit.isUntyped)
                            emitDiag(Severity::Error, "SQ401", opTok, "Cannot add 'float' into 'int' with '+='");
                        lhs = { res };
                    }
                    else if (!eitherVar && !unit.isUntyped)
                    {
                        emitDiag(Severity::Error, "SQ406", opTok,
                            "Operator '" + opTok.text + "' cannot be applied to '" + lhs.type.ToString() + "' and '" + rhs.type.ToString() + "'");
                        lhs = { TypeRef::Var() };
                    }
                    else
                    {
                        lhs = { lt.IsVar() ? rt : lt };
                    }
                    lhs.symbolName.clear();
                }
                else if (opK == TokKind::Minus || opK == TokKind::MinusAssign)
                {
                    if (lt.base == "vector" && rt.base == "vector")
                    {
                        lhs = { TypeRef::Simple("vector") };
                    }
                    else if (isNumeric(lt) && isNumeric(rt))
                    {
                        TypeRef res = (lt.base == "float" || rt.base == "float") ? TypeRef::Simple("float") : TypeRef::Simple("int");
                        lhs = { res };
                    }
                    else if (!eitherVar && !unit.isUntyped)
                    {
                        emitDiag(Severity::Error, "SQ406", opTok,
                            "Operator '" + opTok.text + "' cannot be applied to '" + lhs.type.ToString() + "' and '" + rhs.type.ToString() + "'");
                        lhs = { TypeRef::Var() };
                    }
                    else
                    {
                        lhs = { TypeRef::Var() };
                    }
                    lhs.symbolName.clear();
                }
                else if (opK == TokKind::Star || opK == TokKind::Slash || opK == TokKind::MulAssign || opK == TokKind::DivAssign)
                {
                    if ((lt.base == "vector" && (rt.base == "vector" || isNumeric(rt))) ||
                        (isNumeric(lt) && rt.base == "vector" && (opK == TokKind::Star)))
                    {
                        lhs = { TypeRef::Simple("vector") };
                    }
                    else if (isNumeric(lt) && isNumeric(rt))
                    {
                        TypeRef res = (lt.base == "float" || rt.base == "float") ? TypeRef::Simple("float") : TypeRef::Simple("int");
                        lhs = { res };
                    }
                    else if (!eitherVar && !unit.isUntyped)
                    {
                        emitDiag(Severity::Error, "SQ406", opTok,
                            "Operator '" + opTok.text + "' cannot be applied to '" + lhs.type.ToString() + "' and '" + rhs.type.ToString() + "'");
                        lhs = { TypeRef::Var() };
                    }
                    else
                    {
                        lhs = { TypeRef::Var() };
                    }
                    lhs.symbolName.clear();
                }
                else if (opK == TokKind::Percent || opK == TokKind::ModAssign)
                {
                    if (isNumeric(lt) && isNumeric(rt))
                    {
                        lhs = { (lt.base == "float" || rt.base == "float") ? TypeRef::Simple("float") : TypeRef::Simple("int") };
                    }
                    else if (!eitherVar && !unit.isUntyped)
                    {
                        emitDiag(Severity::Error, "SQ406", opTok,
                            "Operator '" + opTok.text + "' requires numeric operands, got '" + lhs.type.ToString() + "' and '" + rhs.type.ToString() + "'");
                        lhs = { TypeRef::Var() };
                    }
                    else
                    {
                        lhs = { TypeRef::Var() };
                    }
                    lhs.symbolName.clear();
                }
                else if (opK == TokKind::BitAnd || opK == TokKind::BitOr || opK == TokKind::BitXor ||
                         opK == TokKind::Shl || opK == TokKind::Shr || opK == TokKind::UShr ||
                         opK == TokKind::AndAssign || opK == TokKind::OrAssign || opK == TokKind::XorAssign ||
                         opK == TokKind::ShlAssign || opK == TokKind::ShrAssign || opK == TokKind::UShrAssign)
                {
                    if (!eitherVar && !unit.isUntyped && (!isIntLike(lt) || !isIntLike(rt)))
                    {
                        emitDiag(Severity::Error, "SQ406", opTok,
                            "Bitwise operator '" + opTok.text + "' requires 'int' operands, got '" + lhs.type.ToString() + "' and '" + rhs.type.ToString() + "'");
                    }
                    lhs = { TypeRef::Simple("int") };
                    lhs.symbolName.clear();
                }
                else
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
                if (cur.pos == before) cur.Advance();
            }
            scopes.pop_back();
            if (!cur.Match(TokKind::RBrace))
                emitDiag(Severity::Error, "SQ117", cur.Peek(), "Expected '}'");
        };

        auto parseVarDeclTail = [&](const TypeRef& declType, bool explicitType)
        {
            for (;;)
            {
                if (!cur.Check(TokKind::Identifier)) break;
                Token vTok = cur.Advance();
                TypeRef effType = declType;
                if (cur.Match(TokKind::Assign))
                {
                    Token eqTok = cur.Prev();
                    ExprResult init = parseExpr(0, false);
                    if (explicitType && !declType.IsVar())
                    {
                        emitTypeCheck(eqTok, declType, init.type, "SQ401",
                            "initialization of '" + vTok.text + "'");
                    }
                    else if (effType.IsVar() && !init.type.IsVar() && !init.type.IsNull())
                    {
                        effType = init.type;
                    }
                }
                declareLocal(vTok.text, effType, explicitType);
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
                if (cur.Check(TokKind::KwFunction) && cur.Peek(1).kind == TokKind::Identifier && cur.Peek(2).kind != TokKind::LParen && cur.Peek(2).kind != TokKind::DoubleColon)
                {
                    cur.Advance(); cur.Advance();
                    return;
                }
                parseStmt();
                return;
            }

            if (t.kind == TokKind::KwStruct)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                if (cur.Check(TokKind::Identifier) && !cur.Peek().precededByNewline) cur.Advance();
                return;
            }

            if (t.kind == TokKind::KwEnum)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                return;
            }

            if (t.kind == TokKind::KwTypedef)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                size_t tEnd = cur.pos;
                if (TryScanType(toks, tEnd, isType, nullptr, true)) cur.pos = tEnd;
                return;
            }

            if (t.kind == TokKind::KwClass)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Match(TokKind::KwExtends) && cur.Check(TokKind::Identifier)) cur.Advance();
                if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                return;
            }

            // `const [Type | struct { ... }] Name = expr`
            if (t.kind == TokKind::KwConst)
            {
                cur.Advance();
                TypeRef cType = TypeRef::Var();
                bool hasExplicit = false;
                if (cur.Check(TokKind::KwStruct))
                {
                    cur.Advance();
                    if (cur.Check(TokKind::LBrace)) SkipBraceBlock(toks, cur.pos);
                }
                else
                {
                    size_t tEnd = cur.pos;
                    TypeRef scanned;
                    if (TryScanType(toks, tEnd, isType, &scanned, true) && tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                    {
                        cType = scanned;
                        cur.pos = tEnd;
                        hasExplicit = true;
                    }
                }
                Token nmTok = cur.Peek();
                bool hasName = false;
                if (cur.Check(TokKind::Identifier))
                {
                    nmTok = cur.Advance();
                    hasName = true;
                }
                if (cur.Match(TokKind::Assign))
                {
                    Token eqTok = cur.Prev();
                    ExprResult init = parseExpr(0, false);
                    if (hasExplicit && !cType.IsVar())
                        emitTypeCheck(eqTok, cType, init.type, "SQ401", "const '" + nmTok.text + "'");
                    else if (!hasExplicit && !init.type.IsVar() && !init.type.IsNull())
                        cType = init.type;
                }
                if (hasName)
                    declareLocal(nmTok.text, cType, hasExplicit);
                return;
            }

            if (t.kind == TokKind::KwLocal)
            {
                cur.Advance();
                parseVarDeclTail(TypeRef::Var(), false);
                return;
            }

            if (t.kind == TokKind::KwFunction)
            {
                cur.Advance();
                if (cur.Check(TokKind::Identifier))
                {
                    cur.Advance();
                    if (cur.Match(TokKind::DoubleColon) && (cur.Check(TokKind::Identifier) || cur.Check(TokKind::KwConstructor)))
                        cur.Advance();
                }
                parseAnonFunction(TypeRef::Var());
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
                        if (cur.Match(TokKind::KwLocal))
                        {
                            parseVarDeclTail(TypeRef::Var(), false);
                        }
                        else
                        {
                            size_t tEnd = cur.pos;
                            TypeRef dType;
                            if (TryScanType(toks, tEnd, isType, &dType, false) && tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                            {
                                cur.pos = tEnd;
                                parseVarDeclTail(dType, true);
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
                    struct ForeachVar { Token tok; TypeRef type; bool hasExplicit = false; };
                    std::vector<ForeachVar> fvars;
                    auto readForeachVar = [&]()
                    {
                        size_t tEnd = cur.pos;
                        TypeRef vType = TypeRef::Var();
                        if (TryScanType(toks, tEnd, isType, &vType, true) && tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier)
                        {
                            cur.pos = tEnd;
                            fvars.push_back({ cur.Advance(), vType, true });
                        }
                        else if (cur.Check(TokKind::Identifier))
                        {
                            fvars.push_back({ cur.Advance(), TypeRef::Var(), false });
                        }
                    };
                    readForeachVar();
                    if (cur.Match(TokKind::Comma)) readForeachVar();
                    cur.Match(TokKind::KwIn);
                    ExprResult container = parseExpr(0, false);
                    cur.Match(TokKind::RParen);

                    TypeRef cType = ResolveType(unit, container.type);
                    TypeRef inferredKey = TypeRef::Var();
                    TypeRef inferredVal = TypeRef::Var();
                    if (cType.base == "array")
                    {
                        inferredKey = TypeRef::Simple("int");
                        inferredVal = cType.elemType.empty() ? TypeRef::Var() : TypeRef::Parse(cType.elemType);
                    }
                    else if (cType.base == "table")
                    {
                        inferredKey = cType.keyType.empty() ? TypeRef::Var() : TypeRef::Parse(cType.keyType);
                        inferredVal = cType.valType.empty() ? TypeRef::Var() : TypeRef::Parse(cType.valType);
                    }
                    else if (cType.base == "string")
                    {
                        inferredKey = TypeRef::Simple("int");
                        inferredVal = TypeRef::Simple("int");
                    }

                    if (fvars.size() == 1)
                    {
                        if (fvars[0].hasExplicit && !inferredVal.IsVar())
                            emitTypeCheck(fvars[0].tok, fvars[0].type, inferredVal, "SQ401", "foreach variable '" + fvars[0].tok.text + "'");
                        TypeRef useT = fvars[0].hasExplicit ? fvars[0].type : inferredVal;
                        declareLocal(fvars[0].tok.text, useT, fvars[0].hasExplicit);
                    }
                    else if (fvars.size() >= 2)
                    {
                        if (fvars[0].hasExplicit && !inferredKey.IsVar())
                            emitTypeCheck(fvars[0].tok, fvars[0].type, inferredKey, "SQ401", "foreach key '" + fvars[0].tok.text + "'");
                        if (fvars[1].hasExplicit && !inferredVal.IsVar())
                            emitTypeCheck(fvars[1].tok, fvars[1].type, inferredVal, "SQ401", "foreach value '" + fvars[1].tok.text + "'");
                        declareLocal(fvars[0].tok.text, fvars[0].hasExplicit ? fvars[0].type : inferredKey, fvars[0].hasExplicit);
                        declareLocal(fvars[1].tok.text, fvars[1].hasExplicit ? fvars[1].type : inferredVal, fvars[1].hasExplicit);
                    }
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
                            declareLocal(cur.Advance().text, TypeRef::Var(), false);
                        cur.Match(TokKind::RParen);
                    }
                    parseStmt();
                    scopes.pop_back();
                }
                return;
            }
            if (t.kind == TokKind::KwReturn)
            {
                Token retTok = cur.Advance();
                bool hasExpr = !cur.AtEnd() && !cur.Check(TokKind::Semicolon) && !cur.Check(TokKind::RBrace) && !cur.Peek().precededByNewline;
                if (hasExpr)
                {
                    ExprResult rv = parseExpr(0, false);
                    if (!funcRetStack.empty() && !unit.isUntyped)
                    {
                        const TypeRef& expectedRet = funcRetStack.back();
                        if (expectedRet.IsVoid())
                        {
                            if (!rv.type.IsVoid())
                            {
                                emitDiag(Severity::Error, "SQ404", retTok,
                                    "Void function cannot return a value of type '" + rv.type.ToString() + "'");
                            }
                        }
                        else if (!expectedRet.IsVar())
                        {
                            emitTypeCheck(retTok, expectedRet, rv.type, "SQ405", "return statement");
                        }
                    }
                }
                else
                {
                    if (!funcRetStack.empty() && !unit.isUntyped)
                    {
                        const TypeRef& expectedRet = funcRetStack.back();
                        if (!expectedRet.IsVoid() && !expectedRet.IsVar())
                        {
                            emitDiag(Severity::Error, "SQ405", retTok,
                                "Non-void function must return a value of type '" + expectedRet.ToString() + "'");
                        }
                    }
                }
                cur.Match(TokKind::Semicolon);
                return;
            }
            if (t.kind == TokKind::KwYield || t.kind == TokKind::KwThrow || t.kind == TokKind::KwWait)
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

            // Standalone statement `expect <Type>( varName )` narrows `varName` in the current scope!
            if (t.kind == TokKind::KwExpect)
            {
                cur.Advance();
                TypeRef targetType = TypeRef::Var();
                size_t tEnd = cur.pos;
                if (TryScanType(toks, tEnd, isType, &targetType, /*allowUnknown=*/true))
                    cur.pos = tEnd;
                if (cur.Match(TokKind::LParen))
                {
                    if (!cur.Check(TokKind::RParen))
                    {
                        ExprResult inner = parseExpr(0, false);
                        if (!inner.symbolName.empty() && !targetType.IsVar() && lookupLocal(inner.symbolName) != nullptr)
                        {
                            if (!scopes.empty())
                            {
                                scopes.back().locals[inner.symbolName] = targetType;
                                scopes.back().explicitlyTyped.insert(inner.symbolName);
                            }
                        }
                    }
                    cur.Match(TokKind::RParen);
                }
                cur.Match(TokKind::Semicolon);
                return;
            }

            // Typed function definition OR typed variable declaration
            size_t tEnd = cur.pos;
            TypeRef declType;
            if (TryScanType(toks, tEnd, isType, &declType, /*allowUnknown=*/false))
            {
                if (tEnd < toks.size() && toks[tEnd].kind == TokKind::KwFunction &&
                    tEnd + 1 < toks.size() && toks[tEnd + 1].kind == TokKind::Identifier)
                {
                    cur.pos = tEnd + 2;
                    parseAnonFunction(declType);
                    return;
                }
                if (tEnd < toks.size() && toks[tEnd].kind == TokKind::Identifier && !toks[tEnd].precededByNewline)
                {
                    cur.pos = tEnd;
                    parseVarDeclTail(declType, true);
                    cur.Match(TokKind::Semicolon);
                    return;
                }
            }

            if (cur.Check(TokKind::Identifier) && cur.Peek(1).kind == TokKind::Identifier && !cur.Peek(1).precededByNewline)
            {
                TypeRef guessType = TypeRef::Simple(cur.Advance().text);
                parseVarDeclTail(guessType, true);
                cur.Match(TokKind::Semicolon);
                return;
            }

            parseExpr(0, false);
            cur.Match(TokKind::Semicolon);
        };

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
        // r5apex.exe CSquirrelVM::Init always compiles init.nut before scripts.rson
        // (defines global function printl and core engine structs like TraceResults, Party, etc.)
        if (fs::exists(vscriptsRoot + "/init.nut"))
            scriptList.push_back("init.nut");
        ParseRsonScriptList(mainRson, env, scriptList, diagnostics);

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

        for (auto& unit : m_units)
            IndexUnitPass1(unit, diagnostics);

        m_api.RebuildEntityMethodIndex();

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
