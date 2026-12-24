#pragma once
#include "diagnostic.hpp"
#include "types.hpp"
#include <climits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sqc
{
    struct FuncSig
    {
        std::string name;
        std::string returnType;
        TypeRef parsedReturnType;
        std::string rawParams;
        std::vector<ParamInfo> params;
        int minArgs = 0;
        int maxArgs = 0;
        bool variadic = false;
        bool unknownArity = false;
        bool skipParamTypes = false; // e.g. Hud_* or help-string-only bindings with untyped params
        bool isNative = false;
        std::string definedFile;
        int definedLine = 0;
    };

    struct ClassInfo
    {
        std::string name;
        std::string baseName;
        std::unordered_map<std::string, FuncSig> methods;
        std::unordered_set<std::string> scriptFields;
    };

    struct NativeAPI
    {
        VMKind vm = VMKind::SERVER;
        std::unordered_map<std::string, FuncSig> functions;
        std::unordered_map<std::string, ClassInfo> classes;
        std::unordered_map<std::string, std::string> rootGlobals;
        std::unordered_map<std::string, std::string> constants; // name -> type
        std::unordered_map<std::string, std::unordered_set<std::string>> enums;
        std::unordered_set<std::string> nativeTypes; // native structs like TraceResults, VisibleEntityInCone, etc.

        // Flattened lookup of all methods across all native classes in this VM (for `entity` receiver checks)
        std::unordered_map<std::string, std::vector<const FuncSig*>> allEntityMethods;
        // Built-in delegate methods (array, string, table, vector, float, int, closure, thread, weakref)
        std::unordered_map<std::string, std::unordered_set<std::string>> builtinMethods;

        bool LoadFromJson(const std::string& jsonPath, std::string* errOut = nullptr);
        bool MergeFromJson(const std::string& jsonPath, std::string* errOut = nullptr);
        int LoadFromSdkSourceDir(const std::string& sdkSrcDir);
        void RegisterStdlib();
        void RebuildEntityMethodIndex();

        // Check if a method exists on a specific native class (walking inheritance chain)
        const FuncSig* FindClassMethod(const std::string& className, const std::string& methodName) const;
        // Check if a method exists on ANY native entity class in this VM
        bool HasAnyEntityMethod(const std::string& methodName) const;
        // Check if `derived` inherits from `base` in native class hierarchy
        bool IsClassDerivedFrom(const std::string& derived, const std::string& base) const;
    };

    void ParseParamStringArity(const std::string& params, bool variadicHint, int& minArgs, int& maxArgs, bool& variadic);
    void ParseNativeParamTypes(const std::string& params, std::vector<ParamInfo>& outParams);
}
