#include "rson.hpp"
#include <cctype>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace sqc
{
    bool RsonEnv::EvalIdentifier(const std::string& id) const
    {
        if (id == "SERVER") return vm == VMKind::SERVER;
        if (id == "CLIENT") return vm == VMKind::CLIENT;
        if (id == "UI")     return vm == VMKind::UI;
        if (id == "DEV" || id == "DEVELOPER") return dev;
        if (id == "MP")     return mp && vm != VMKind::UI;
        if (id == "SP")     return sp;
        if (id == "PC_PROG") return pc;
        if (id == "CONSOLE_PROG" || id == "DURANGO_PROG" || id == "PS4_PROG") return false;
        if (id == "LOBBY")  return lobby;
        if (id == "LISTEN_SERVER") return true;
        if (id == "true" || id == "TRUE") return true;
        if (id == "false" || id == "FALSE") return false;
        if (id.rfind("MAP_", 0) == 0)
            return !mapName.empty() && id.substr(4) == mapName;
        if (id.rfind("GAMEMODE_", 0) == 0)
            return !gamemode.empty() && id.substr(9) == gamemode;
        auto it = extraDefines.find(id);
        if (it != extraDefines.end())
            return it->second;
        return false;
    }

    namespace
    {
        struct CondParser
        {
            const std::string& src;
            size_t pos = 0;
            const RsonEnv& env;
            std::string error;

            void SkipWS()
            {
                while (pos < src.size() && std::isspace((unsigned char)src[pos]))
                    ++pos;
            }

            bool Match(const char* s)
            {
                SkipWS();
                size_t len = std::char_traits<char>::length(s);
                if (pos + len <= src.size() && src.compare(pos, len, s) == 0)
                {
                    pos += len;
                    return true;
                }
                return false;
            }

            int ParseOr()
            {
                int lhs = ParseAnd();
                while (Match("||"))
                {
                    int rhs = ParseAnd();
                    lhs = (lhs || rhs) ? 1 : 0;
                }
                return lhs;
            }

            int ParseAnd()
            {
                int lhs = ParseEq();
                while (Match("&&"))
                {
                    int rhs = ParseEq();
                    lhs = (lhs && rhs) ? 1 : 0;
                }
                return lhs;
            }

            int ParseEq()
            {
                int lhs = ParseUnary();
                for (;;)
                {
                    if (Match("==")) { int rhs = ParseUnary(); lhs = (lhs == rhs) ? 1 : 0; }
                    else if (Match("!=")) { int rhs = ParseUnary(); lhs = (lhs != rhs) ? 1 : 0; }
                    else if (Match(">=")) { int rhs = ParseUnary(); lhs = (lhs >= rhs) ? 1 : 0; }
                    else if (Match("<=")) { int rhs = ParseUnary(); lhs = (lhs <= rhs) ? 1 : 0; }
                    else if (Match(">"))  { int rhs = ParseUnary(); lhs = (lhs > rhs) ? 1 : 0; }
                    else if (Match("<"))  { int rhs = ParseUnary(); lhs = (lhs < rhs) ? 1 : 0; }
                    else break;
                }
                return lhs;
            }

            int ParseUnary()
            {
                SkipWS();
                if (pos < src.size() && src[pos] == '!')
                {
                    ++pos;
                    return ParseUnary() ? 0 : 1;
                }
                return ParsePrimary();
            }

            int ParsePrimary()
            {
                SkipWS();
                if (pos >= src.size())
                {
                    if (error.empty()) error = "Unexpected end of condition expression";
                    return 0;
                }
                if (src[pos] == '(')
                {
                    ++pos;
                    int v = ParseOr();
                    SkipWS();
                    if (pos < src.size() && src[pos] == ')') ++pos;
                    else if (error.empty()) error = "Expected ')' in condition expression";
                    return v;
                }
                if (std::isdigit((unsigned char)src[pos]) || (src[pos] == '-' && pos + 1 < src.size() && std::isdigit((unsigned char)src[pos + 1])))
                {
                    size_t start = pos;
                    if (src[pos] == '-') ++pos;
                    while (pos < src.size() && (std::isalnum((unsigned char)src[pos]) || src[pos] == '_'))
                        ++pos;
                    try { return std::stoi(src.substr(start, pos - start), nullptr, 0); }
                    catch (...) { return 0; }
                }
                if (std::isalpha((unsigned char)src[pos]) || src[pos] == '_')
                {
                    size_t start = pos;
                    while (pos < src.size() && (std::isalnum((unsigned char)src[pos]) || src[pos] == '_' || src[pos] == '.'))
                        ++pos;
                    std::string id = src.substr(start, pos - start);
                    return env.EvalIdentifier(id) ? 1 : 0;
                }
                if (error.empty())
                    error = std::string("Unexpected character '") + src[pos] + "' in condition";
                ++pos;
                return 0;
            }
        };

        std::string StripComments(const std::string& src)
        {
            std::string out;
            out.reserve(src.size());
            bool inStr = false;
            for (size_t i = 0; i < src.size(); ++i)
            {
                char c = src[i];
                if (inStr)
                {
                    out.push_back(c);
                    if (c == '\\' && i + 1 < src.size())
                        out.push_back(src[++i]);
                    else if (c == '"')
                        inStr = false;
                    continue;
                }
                if (c == '"')
                {
                    inStr = true;
                    out.push_back(c);
                }
                else if (c == '/' && i + 1 < src.size() && src[i + 1] == '/')
                {
                    while (i < src.size() && src[i] != '\n') ++i;
                    if (i < src.size()) out.push_back('\n');
                }
                else if (c == '/' && i + 1 < src.size() && src[i + 1] == '*')
                {
                    i += 2;
                    while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/'))
                    {
                        if (src[i] == '\n') out.push_back('\n');
                        ++i;
                    }
                    if (i + 1 < src.size()) ++i;
                }
                else
                {
                    out.push_back(c);
                }
            }
            return out;
        }
    }

    bool EvalConditionExpr(const std::string& expr, const RsonEnv& env, std::string* errOut)
    {
        CondParser p{ expr, 0, env, {} };
        int val = p.ParseOr();
        p.SkipWS();
        if (p.pos < expr.size() && p.error.empty())
            p.error = "Trailing tokens in condition: " + expr.substr(p.pos);
        if (errOut) *errOut = p.error;
        return val != 0;
    }

    bool ParseRsonScriptList(
        const std::string& rsonPath,
        const RsonEnv& env,
        std::vector<std::string>& outScripts,
        std::vector<Diagnostic>& diagnostics)
    {
        std::ifstream ifs(rsonPath, std::ios::binary);
        if (!ifs.is_open())
        {
            diagnostics.push_back({ Severity::Error, "SQ010", env.vm, rsonPath, 1, 1, "Failed to open RSON script list" });
            return false;
        }

        std::ostringstream ss;
        ss << ifs.rdbuf();
        std::string clean = StripComments(ss.str());

        std::unordered_set<std::string> seen(outScripts.begin(), outScripts.end());

        size_t pos = 0;
        int line = 1;
        auto skipWS = [&]()
        {
            while (pos < clean.size() && std::isspace((unsigned char)clean[pos]))
            {
                if (clean[pos] == '\n') ++line;
                ++pos;
            }
        };

        auto readToken = [&]() -> std::string
        {
            skipWS();
            if (pos >= clean.size()) return {};
            if (clean[pos] == '"')
            {
                ++pos;
                std::string s;
                while (pos < clean.size() && clean[pos] != '"')
                {
                    if (clean[pos] == '\n') ++line;
                    s.push_back(clean[pos++]);
                }
                if (pos < clean.size()) ++pos;
                return s;
            }
            if (clean[pos] == '[' || clean[pos] == ']' || clean[pos] == ':')
            {
                return std::string(1, clean[pos++]);
            }
            size_t start = pos;
            while (pos < clean.size() && !std::isspace((unsigned char)clean[pos]) &&
                   clean[pos] != ':' && clean[pos] != '[' && clean[pos] != ']' && clean[pos] != '"')
            {
                ++pos;
            }
            return clean.substr(start, pos - start);
        };

        bool currentWhenActive = true;
        while (pos < clean.size())
        {
            std::string tok = readToken();
            if (tok.empty()) break;

            if (tok == "When")
            {
                std::string colon = readToken();
                if (colon != ":")
                {
                    diagnostics.push_back({ Severity::Error, "SQ011", env.vm, rsonPath, line, 1, "Expected ':' after When" });
                    return false;
                }
                std::string cond = readToken();
                std::string err;
                currentWhenActive = EvalConditionExpr(cond, env, &err);
                if (!err.empty())
                {
                    diagnostics.push_back({ Severity::Warning, "SQ012", env.vm, rsonPath, line, 1, "RSON When condition warning: " + err });
                }
            }
            else if (tok == "Scripts")
            {
                std::string colon = readToken();
                std::string openB = readToken();
                if (colon != ":" || openB != "[")
                {
                    diagnostics.push_back({ Severity::Error, "SQ011", env.vm, rsonPath, line, 1, "Expected ': [' after Scripts" });
                    return false;
                }
                while (pos < clean.size())
                {
                    std::string item = readToken();
                    if (item.empty() || item == "]") break;
                    if (currentWhenActive)
                    {
                        // Normalize path separators
                        for (char& ch : item) if (ch == '\\') ch = '/';
                        if (seen.insert(item).second)
                            outScripts.push_back(item);
                    }
                }
                currentWhenActive = true;
            }
        }
        return true;
    }
}
