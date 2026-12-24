#pragma once
#include "diagnostic.hpp"
#include "rson.hpp"
#include <string>
#include <vector>

namespace sqc
{
    // Evaluates #if / #elseif / #else / #endif / #document while preserving exact 1-to-1 line numbers.
    // Also dynamically evaluates `const [bool|int] NAME = true|false|0|1` in file scope and propagates
    // `global const [bool|int]` into `globalEnv.extraDefines` (matching r5apex.exe compile order).
    std::string PreprocessSquirrel(
        const std::string& source,
        const std::string& filePath,
        RsonEnv& globalEnv,
        std::vector<Diagnostic>& diagnostics
    );
}
