#include "preprocessor.hpp"
#include <cctype>
#include <vector>

namespace sqc
{
    namespace
    {
        struct IfFrame
        {
            bool parentActive;
            bool branchTaken;
            bool curActive;
            bool seenElse;
            int startLine;
        };

        std::string TrimLineComment(const std::string& s)
        {
            size_t p = s.find("//");
            if (p != std::string::npos)
                return s.substr(0, p);
            return s;
        }

        // Detect top-level `[global] const [bool|int] NAME = <bool/int expr>` so subsequent `#if NAME`
        // directives in this file (or subsequent files for `global const`) match r5apex.exe!
        void TryRecordConstDefine(std::string_view lineView, RsonEnv& localEnv, RsonEnv& globalEnv)
        {
            std::string clean = TrimLineComment(std::string(lineView));
            size_t p = 0;
            auto skipWS = [&]() { while (p < clean.size() && std::isspace((unsigned char)clean[p])) ++p; };
            auto readWord = [&]() -> std::string
            {
                skipWS();
                size_t st = p;
                while (p < clean.size() && (std::isalnum((unsigned char)clean[p]) || clean[p] == '_')) ++p;
                return clean.substr(st, p - st);
            };

            std::string w = readWord();
            bool isGlobal = false;
            if (w == "global") { isGlobal = true; w = readWord(); }
            if (w != "const") return;

            std::string nameOrType = readWord();
            if (nameOrType.empty()) return;

            std::string name = nameOrType;
            if (nameOrType == "bool" || nameOrType == "int")
            {
                name = readWord();
                if (name.empty()) return;
            }

            skipWS();
            if (p >= clean.size() || clean[p] != '=') return;
            ++p;
            skipWS();
            if (p >= clean.size()) return;

            std::string rhs = clean.substr(p);
            while (!rhs.empty() && (std::isspace((unsigned char)rhs.back()) || rhs.back() == ';'))
                rhs.pop_back();
            if (rhs.empty()) return;

            // Only evaluate simple boolean/integer/identifier const expressions
            bool simple = true;
            for (char c : rhs)
            {
                if (!(std::isalnum((unsigned char)c) || c == '_' || c == ' ' || c == '\t' ||
                      c == '!' || c == '&' || c == '|' || c == '(' || c == ')' || c == '=' || c == '<' || c == '>'))
                {
                    simple = false;
                    break;
                }
            }
            if (!simple) return;

            std::string err;
            bool val = EvalConditionExpr(rhs, localEnv, &err);
            if (err.empty())
            {
                localEnv.extraDefines[name] = val;
                if (isGlobal)
                    globalEnv.extraDefines[name] = val;
            }
        }
    }

    std::string PreprocessSquirrel(
        const std::string& source,
        const std::string& filePath,
        RsonEnv& globalEnv,
        std::vector<Diagnostic>& diagnostics)
    {
        std::string out;
        out.reserve(source.size());

        RsonEnv localEnv = globalEnv;
        std::vector<IfFrame> stack;
        auto isActive = [&]() -> bool
        {
            return stack.empty() ? true : stack.back().curActive;
        };

        int lineNum = 1;
        size_t i = 0;
        bool inBlockComment = false;

        while (i <= source.size())
        {
            size_t lineStart = i;
            while (i < source.size() && source[i] != '\n')
                ++i;
            size_t lineEnd = i;
            bool hasNL = (i < source.size() && source[i] == '\n');
            if (hasNL) ++i;

            size_t cleanEnd = lineEnd;
            if (cleanEnd > lineStart && source[cleanEnd - 1] == '\r')
                --cleanEnd;

            std::string_view lineView(source.data() + lineStart, cleanEnd - lineStart);

            bool handledDirective = false;
            if (!inBlockComment)
            {
                size_t p = 0;
                while (p < lineView.size() && (lineView[p] == ' ' || lineView[p] == '\t'))
                    ++p;

                if (p < lineView.size() && lineView[p] == '#')
                {
                    size_t dStart = p + 1;
                    size_t dEnd = dStart;
                    while (dEnd < lineView.size() && std::isalpha((unsigned char)lineView[dEnd]))
                        ++dEnd;
                    std::string dir(lineView.substr(dStart, dEnd - dStart));
                    std::string rest = TrimLineComment(std::string(lineView.substr(dEnd)));

                    if (dir == "if")
                    {
                        bool parent = isActive();
                        bool cond = false;
                        if (parent)
                        {
                            std::string err;
                            cond = EvalConditionExpr(rest, localEnv, &err);
                            if (!err.empty())
                            {
                                diagnostics.push_back({ Severity::Error, "SQ001", globalEnv.vm, filePath, lineNum, (int)p + 1,
                                    "Invalid #if expression: " + err });
                            }
                        }
                        stack.push_back({ parent, parent && cond, parent && cond, false, lineNum });
                        handledDirective = true;
                    }
                    else if (dir == "elseif" || dir == "elif")
                    {
                        if (stack.empty())
                        {
                            diagnostics.push_back({ Severity::Error, "SQ002", globalEnv.vm, filePath, lineNum, (int)p + 1,
                                "Unexpected #elseif without matching #if" });
                        }
                        else
                        {
                            IfFrame& top = stack.back();
                            if (top.seenElse)
                            {
                                diagnostics.push_back({ Severity::Error, "SQ003", globalEnv.vm, filePath, lineNum, (int)p + 1,
                                    "#elseif after #else" });
                                top.curActive = false;
                            }
                            else if (!top.parentActive || top.branchTaken)
                            {
                                top.curActive = false;
                            }
                            else
                            {
                                std::string err;
                                bool cond = EvalConditionExpr(rest, localEnv, &err);
                                if (!err.empty())
                                {
                                    diagnostics.push_back({ Severity::Error, "SQ001", globalEnv.vm, filePath, lineNum, (int)p + 1,
                                        "Invalid #elseif expression: " + err });
                                }
                                top.curActive = cond;
                                if (cond) top.branchTaken = true;
                            }
                        }
                        handledDirective = true;
                    }
                    else if (dir == "else")
                    {
                        if (stack.empty())
                        {
                            diagnostics.push_back({ Severity::Error, "SQ002", globalEnv.vm, filePath, lineNum, (int)p + 1,
                                "Unexpected #else without matching #if" });
                        }
                        else
                        {
                            IfFrame& top = stack.back();
                            if (top.seenElse)
                            {
                                diagnostics.push_back({ Severity::Error, "SQ003", globalEnv.vm, filePath, lineNum, (int)p + 1,
                                    "Duplicate #else in #if block" });
                                top.curActive = false;
                            }
                            else
                            {
                                top.seenElse = true;
                                top.curActive = top.parentActive && !top.branchTaken;
                                if (top.curActive) top.branchTaken = true;
                            }
                        }
                        handledDirective = true;
                    }
                    else if (dir == "endif")
                    {
                        if (stack.empty())
                        {
                            diagnostics.push_back({ Severity::Error, "SQ002", globalEnv.vm, filePath, lineNum, (int)p + 1,
                                "Unexpected #endif without matching #if" });
                        }
                        else
                        {
                            stack.pop_back();
                        }
                        // Respawn scripts occasionally have trailing code on the same line after `#endif` (e.g. `#endif }`)
                        if (isActive() && !rest.empty())
                            out.append(rest);
                        handledDirective = true;
                    }
                    else if (dir == "document")
                    {
                        handledDirective = true;
                    }
                }
            }

            if (handledDirective)
            {
                if (hasNL) out.push_back('\n');
            }
            else if (isActive())
            {
                if (!inBlockComment)
                    TryRecordConstDefine(lineView, localEnv, globalEnv);

                bool inStr = false;
                bool inVerbatim = false;
                for (size_t k = 0; k < lineView.size(); ++k)
                {
                    char c = lineView[k];
                    if (inBlockComment)
                    {
                        if (c == '*' && k + 1 < lineView.size() && lineView[k + 1] == '/')
                        {
                            inBlockComment = false;
                            ++k;
                        }
                        continue;
                    }
                    if (inStr)
                    {
                        if (inVerbatim)
                        {
                            if (c == '"')
                            {
                                if (k + 1 < lineView.size() && lineView[k + 1] == '"') ++k;
                                else { inStr = false; inVerbatim = false; }
                            }
                        }
                        else
                        {
                            if (c == '\\' && k + 1 < lineView.size()) ++k;
                            else if (c == '"') inStr = false;
                        }
                        continue;
                    }
                    if (c == '/' && k + 1 < lineView.size() && lineView[k + 1] == '/')
                        break;
                    if (c == '/' && k + 1 < lineView.size() && lineView[k + 1] == '*')
                    {
                        inBlockComment = true;
                        ++k;
                        continue;
                    }
                    if ((c == '@' || c == '$') && k + 1 < lineView.size() && lineView[k + 1] == '"')
                    {
                        inStr = true;
                        inVerbatim = (c == '@');
                        ++k;
                        continue;
                    }
                    if (c == '"')
                    {
                        inStr = true;
                        inVerbatim = false;
                    }
                }
                out.append(lineView.data(), lineView.size());
                if (hasNL) out.push_back('\n');
            }
            else
            {
                if (hasNL) out.push_back('\n');
            }

            ++lineNum;
            if (!hasNL) break;
        }

        for (const auto& frame : stack)
        {
            diagnostics.push_back({ Severity::Error, "SQ004", globalEnv.vm, filePath, frame.startLine, 1,
                "Unterminated #if block (missing #endif)" });
        }

        return out;
    }
}
