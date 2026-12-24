#pragma once
#include <cctype>
#include <string>
#include <vector>

namespace sqc
{
    struct TypeRef
    {
        std::string base = "var";
        std::string elemType;   // for array<T>, Obfuscate<T>, fixed array T[N]
        std::string keyType;    // for table<K, V>
        std::string valType;    // for table<K, V>
        bool isOrnull = false;
        bool isConst = false;
        bool isRef = false;
        bool isFuncRef = false;
        std::string funcRetType;
        std::vector<std::string> funcParamTypes;

        static TypeRef Var() { return TypeRef{}; }
        static TypeRef Simple(const std::string& b, bool ornull = false)
        {
            TypeRef t;
            t.base = b.empty() ? "var" : b;
            t.isOrnull = ornull;
            if (t.base == "functionref") t.isFuncRef = true;
            return t;
        }
        static TypeRef ArrayOf(const std::string& elem, bool ornull = false)
        {
            TypeRef t;
            t.base = "array";
            t.elemType = elem.empty() ? "var" : elem;
            t.isOrnull = ornull;
            return t;
        }
        static TypeRef TableOf(const std::string& k, const std::string& v, bool ornull = false)
        {
            TypeRef t;
            t.base = "table";
            t.keyType = k.empty() ? "var" : k;
            t.valType = v.empty() ? "var" : v;
            t.isOrnull = ornull;
            return t;
        }

        bool IsVar() const { return base.empty() || base == "var"; }
        bool IsVoid() const { return base == "void" && !isFuncRef; }
        bool IsNull() const { return base == "null"; }

        std::string ToString() const
        {
            std::string s;
            if (isFuncRef)
            {
                if (!funcRetType.empty()) s += funcRetType + " ";
                s += "functionref";
            }
            else if (base == "array" && !elemType.empty() && elemType != "var")
            {
                s = "array<" + elemType + ">";
            }
            else if (base == "table" && (!keyType.empty() || !valType.empty()) &&
                     (keyType != "var" || valType != "var"))
            {
                s = "table<" + (keyType.empty() ? "var" : keyType) + ", " + (valType.empty() ? "var" : valType) + ">";
            }
            else if (base == "Obfuscate" && !elemType.empty() && elemType != "var")
            {
                s = "Obfuscate<" + elemType + ">";
            }
            else
            {
                s = base.empty() ? "var" : base;
            }
            if (isOrnull) s += " ornull";
            return s;
        }

        static std::string TrimStr(const std::string& in)
        {
            size_t a = 0;
            while (a < in.size() && std::isspace((unsigned char)in[a])) ++a;
            size_t b = in.size();
            while (b > a && std::isspace((unsigned char)in[b - 1])) --b;
            return in.substr(a, b - a);
        }

        static std::vector<std::string> SplitTopLevel(const std::string& in, char sep = ',')
        {
            std::vector<std::string> out;
            int angle = 0, paren = 0, bracket = 0;
            bool inStr = false;
            size_t start = 0;
            for (size_t i = 0; i < in.size(); ++i)
            {
                char c = in[i];
                if (inStr)
                {
                    if (c == '\\' && i + 1 < in.size()) ++i;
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
                else if (c == sep && angle == 0 && paren == 0 && bracket == 0)
                {
                    out.push_back(TrimStr(in.substr(start, i - start)));
                    start = i + 1;
                }
            }
            if (start < in.size())
                out.push_back(TrimStr(in.substr(start)));
            return out;
        }

        // Parse a Respawn Squirrel type string (e.g. "array< entity ornull >", "entity ornull",
        // "table< string, int >", "void functionref( entity )", "ItemFlavor&[3]").
        static TypeRef Parse(const std::string& rawIn)
        {
            std::string s = TrimStr(rawIn);
            if (s.empty()) return Var();

            TypeRef out;

            // Strip leading `const `
            if (s.rfind("const ", 0) == 0)
            {
                out.isConst = true;
                s = TrimStr(s.substr(6));
            }

            // Strip trailing ` ornull` / `&` / `[N]` iteratively
            for (;;)
            {
                if (s.size() >= 7 && s.compare(s.size() - 7, 7, " ornull") == 0)
                {
                    out.isOrnull = true;
                    s = TrimStr(s.substr(0, s.size() - 7));
                    continue;
                }
                if (!s.empty() && s.back() == '&')
                {
                    out.isRef = true;
                    s = TrimStr(s.substr(0, s.size() - 1));
                    continue;
                }
                if (!s.empty() && s.back() == ']')
                {
                    size_t lb = s.rfind('[');
                    if (lb != std::string::npos)
                    {
                        std::string inner = TrimStr(s.substr(0, lb));
                        out.base = "array";
                        out.elemType = inner;
                        return out;
                    }
                }
                break;
            }

            // Check for top-level `functionref` (e.g. `void functionref( entity )` or `functionref`)
            {
                int angle = 0, paren = 0;
                for (size_t i = 0; i < s.size(); ++i)
                {
                    char c = s[i];
                    if (c == '<') ++angle;
                    else if (c == '>' && angle > 0) --angle;
                    else if (c == '(') ++paren;
                    else if (c == ')' && paren > 0) --paren;
                    else if (angle == 0 && paren == 0 && s.compare(i, 11, "functionref") == 0)
                    {
                        bool leftOk = (i == 0 || std::isspace((unsigned char)s[i - 1]));
                        bool rightOk = (i + 11 == s.size() || s[i + 11] == '(' || std::isspace((unsigned char)s[i + 11]));
                        if (leftOk && rightOk)
                        {
                            out.base = "functionref";
                            out.isFuncRef = true;
                            out.funcRetType = TrimStr(s.substr(0, i));
                            size_t lp = s.find('(', i + 11);
                            size_t rp = s.rfind(')');
                            if (lp != std::string::npos && rp != std::string::npos && rp > lp)
                            {
                                std::string inner = TrimStr(s.substr(lp + 1, rp - lp - 1));
                                if (!inner.empty() && inner != "void")
                                {
                                    for (const auto& p : SplitTopLevel(inner))
                                    {
                                        if (!p.empty()) out.funcParamTypes.push_back(p);
                                    }
                                }
                            }
                            return out;
                        }
                    }
                }
            }

            // Check for generic `< ... >`
            size_t lt = s.find('<');
            if (lt != std::string::npos && s.back() == '>')
            {
                std::string head = TrimStr(s.substr(0, lt));
                std::string inner = TrimStr(s.substr(lt + 1, s.size() - lt - 2));
                out.base = head;
                if (head == "array" || head == "Obfuscate")
                {
                    out.elemType = inner.empty() ? "var" : inner;
                }
                else if (head == "table")
                {
                    auto parts = SplitTopLevel(inner);
                    if (parts.size() >= 2)
                    {
                        out.keyType = parts[0];
                        out.valType = parts[1];
                    }
                    else if (parts.size() == 1)
                    {
                        out.keyType = "var";
                        out.valType = parts[0];
                    }
                }
                return out;
            }

            // Plain identifier type (normalize common C++ / Respawn native aliases)
            if (s == "number") s = "float";
            else if (s == "integer") s = "int";
            else if (s == "boolean") s = "bool";
            else if (s == "closure") s = "functionref";
            out.base = s;
            if (out.base == "functionref") out.isFuncRef = true;
            return out;
        }
    };

    struct ParamInfo
    {
        std::string name;
        TypeRef type;
        bool hasDefault = false;
    };
}
