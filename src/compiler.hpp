#pragma once
#include "api.hpp"
#include "diagnostic.hpp"
#include "lexer.hpp"
#include "rson.hpp"
#include "types.hpp"
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sqc
{
    struct StructInfo
    {
        std::string name;
        std::unordered_map<std::string, TypeRef> fields; // fieldName -> full TypeRef
        bool isGlobal = false;
        std::string definedFile;
        int definedLine = 0;
    };

    struct EnumInfo
    {
        std::string name;
        std::unordered_set<std::string> members;
        bool isGlobal = false;
        std::string definedFile;
        int definedLine = 0;
    };

    struct ScriptUnit
    {
        std::string relPath;
        std::string fullPath;
        std::vector<Token> tokens;
        bool isUntyped = false;
        bool globalizeAll = false;
        bool globalizeTyped = false;

        // File-level symbols
        std::unordered_map<std::string, int> declaredGlobalFuncs; // name -> line
        std::unordered_map<std::string, FuncSig> fileFuncs;
        std::unordered_map<std::string, TypeRef> fileVars;    // name -> TypeRef
        std::unordered_map<std::string, TypeRef> fileConsts;  // name -> TypeRef
        std::unordered_map<std::string, StructInfo> fileStructs;
        std::unordered_map<std::string, EnumInfo> fileEnums;
        std::unordered_map<std::string, TypeRef> fileTypedefs; // alias -> target TypeRef
    };

    struct CompileStats
    {
        int filesCompiled = 0;
        int globalFuncs = 0;
        int globalStructs = 0;
        int globalEnums = 0;
        int globalConsts = 0;
        int errors = 0;
        int warnings = 0;
        double elapsedMs = 0.0;
    };

    enum class AssignCheck
    {
        Ok,
        TypeMismatch,
        OrnullMismatch,
        VoidValue,
    };

    class VMCompiler
    {
    public:
        VMCompiler(VMKind vm, const NativeAPI& nativeApi);

        CompileStats CompileProject(
            const std::string& platformDir,
            const std::vector<std::string>& levelNames,
            const std::vector<std::string>& extraScripts,
            bool devMode,
            std::vector<Diagnostic>& diagnostics
        );

    private:
        VMKind m_vm;
        NativeAPI m_api; // mutable copy so script-registered class methods/fields get added
        std::vector<ScriptUnit> m_units;

        // Global script symbols across all units in this VM
        std::unordered_map<std::string, FuncSig> m_globalFuncs;
        std::unordered_map<std::string, TypeRef> m_globalVars;
        std::unordered_map<std::string, TypeRef> m_globalConsts;
        std::unordered_map<std::string, StructInfo> m_globalStructs;
        std::unordered_map<std::string, EnumInfo> m_globalEnums;
        std::unordered_map<std::string, TypeRef> m_globalTypedefs;
        std::unordered_set<std::string> m_knownTypeNames;
        int m_anonStructCounter = 0;

        bool IsKnownTypeName(const ScriptUnit& unit, const std::string& name) const;
        bool IsEnumTypeName(const ScriptUnit& unit, const std::string& name) const;
        TypeRef ResolveType(const ScriptUnit& unit, const TypeRef& t) const;
        AssignCheck CheckAssignable(const ScriptUnit& unit, const TypeRef& expected, const TypeRef& actual) const;
        const StructInfo* FindStruct(const ScriptUnit& unit, const std::string& name) const;
        const EnumInfo* FindEnum(const ScriptUnit& unit, const std::string& name) const;
        const FuncSig* FindFunction(const ScriptUnit& unit, const std::string& name) const;
        bool HasGlobalOrNativeSymbol(const ScriptUnit& unit, const std::string& name) const;

        void IndexUnitPass1(ScriptUnit& unit, std::vector<Diagnostic>& diagnostics);
        void CheckUnitPass2(ScriptUnit& unit, bool devMode, std::vector<Diagnostic>& diagnostics);
    };
}
