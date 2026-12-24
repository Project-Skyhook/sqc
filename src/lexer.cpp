#include "lexer.hpp"
#include <cctype>
#include <unordered_map>

namespace sqc
{
    static const std::unordered_map<std::string, TokKind> kKeywords = {
        { "global", TokKind::KwGlobal },
        { "function", TokKind::KwFunction },
        { "struct", TokKind::KwStruct },
        { "enum", TokKind::KwEnum },
        { "const", TokKind::KwConst },
        { "typedef", TokKind::KwTypedef },
        { "local", TokKind::KwLocal },
        { "if", TokKind::KwIf },
        { "else", TokKind::KwElse },
        { "for", TokKind::KwFor },
        { "foreach", TokKind::KwForeach },
        { "while", TokKind::KwWhile },
        { "do", TokKind::KwDo },
        { "switch", TokKind::KwSwitch },
        { "case", TokKind::KwCase },
        { "default", TokKind::KwDefault },
        { "break", TokKind::KwBreak },
        { "continue", TokKind::KwContinue },
        { "return", TokKind::KwReturn },
        { "yield", TokKind::KwYield },
        { "try", TokKind::KwTry },
        { "catch", TokKind::KwCatch },
        { "throw", TokKind::KwThrow },
        { "in", TokKind::KwIn },
        { "instanceof", TokKind::KwInstanceof },
        { "typeof", TokKind::KwTypeof },
        { "delete", TokKind::KwDelete },
        { "clone", TokKind::KwClone },
        { "class", TokKind::KwClass },
        { "extends", TokKind::KwExtends },
        { "constructor", TokKind::KwConstructor },
        { "static", TokKind::KwStatic },
        { "true", TokKind::KwTrue },
        { "false", TokKind::KwFalse },
        { "null", TokKind::KwNull },
        { "untyped", TokKind::KwUntyped },
        { "globalize_all_functions", TokKind::KwGlobalizeAll },
        { "globalize_typed_functions", TokKind::KwGlobalizeTyped },
        { "globalize_typed_funtions", TokKind::KwGlobalizeTyped },
        { "expect", TokKind::KwExpect },
        { "ornull", TokKind::KwOrnull },
        { "functionref", TokKind::KwFunctionref },
        { "thread", TokKind::KwThread },
        { "waitthread", TokKind::KwWaitthread },
        { "waitthreadsolo", TokKind::KwWaitthreadsolo },
        { "delaythread", TokKind::KwDelaythread },
        { "wait", TokKind::KwWait },
        { "delegate", TokKind::KwDelegate },
        { "unreachable", TokKind::KwUnreachable },
        { "structdef", TokKind::KwStructdef },
    };

    const char* TokKindName(TokKind k)
    {
        switch (k)
        {
        case TokKind::Eof: return "<eof>";
        case TokKind::Identifier: return "identifier";
        case TokKind::IntLit: return "int";
        case TokKind::FloatLit: return "float";
        case TokKind::StringLit: return "string";
        case TokKind::AssetLit: return "asset";
        case TokKind::CharLit: return "char";
        case TokKind::LParen: return "'('";
        case TokKind::RParen: return "')'";
        case TokKind::LBrace: return "'{'";
        case TokKind::RBrace: return "'}'";
        case TokKind::LBracket: return "'['";
        case TokKind::RBracket: return "']'";
        case TokKind::Semicolon: return "';'";
        case TokKind::Comma: return "','";
        case TokKind::Dot: return "'.'";
        case TokKind::Colon: return "':'";
        default: return "token";
        }
    }

    std::vector<Token> LexSquirrel(
        const std::string& src,
        const std::string& filePath,
        VMKind vm,
        std::vector<Diagnostic>& diagnostics)
    {
        std::vector<Token> tokens;
        tokens.reserve(src.size() / 4);

        size_t i = 0;
        int line = 1;
        int col = 1;
        bool sawNewline = true;

        auto advance = [&]() -> char
        {
            char c = src[i++];
            if (c == '\n') { ++line; col = 1; sawNewline = true; }
            else { ++col; }
            return c;
        };

        auto peek = [&](size_t off = 0) -> char
        {
            return (i + off < src.size()) ? src[i + off] : '\0';
        };

        // Strip UTF-8 BOM if present
        if (src.size() >= 3 && (unsigned char)src[0] == 0xEF && (unsigned char)src[1] == 0xBB && (unsigned char)src[2] == 0xBF)
            i = 3;

        while (i < src.size())
        {
            char c = peek();

            // Whitespace
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f')
            {
                advance();
                continue;
            }

            // Line comment
            if (c == '/' && peek(1) == '/')
            {
                while (i < src.size() && peek() != '\n') advance();
                continue;
            }

            // Block comment
            if (c == '/' && peek(1) == '*')
            {
                int startLine = line, startCol = col;
                advance(); advance();
                bool closed = false;
                while (i < src.size())
                {
                    if (peek() == '*' && peek(1) == '/')
                    {
                        advance(); advance();
                        closed = true;
                        break;
                    }
                    advance();
                }
                if (!closed)
                {
                    diagnostics.push_back({ Severity::Error, "SQ101", vm, filePath, startLine, startCol, "Unterminated block comment" });
                }
                continue;
            }

            int tokLine = line;
            int tokCol = col;
            bool nl = sawNewline;
            sawNewline = false;

            auto emit = [&](TokKind k, std::string text)
            {
                tokens.push_back({ k, std::move(text), tokLine, tokCol, nl });
            };

            // Asset literal $"..."
            if (c == '$' && peek(1) == '"')
            {
                advance(); advance();
                std::string val;
                bool closed = false;
                while (i < src.size())
                {
                    char sc = advance();
                    if (sc == '\\' && i < src.size()) { val.push_back(sc); val.push_back(advance()); }
                    else if (sc == '"') { closed = true; break; }
                    else if (sc == '\n') { break; }
                    else val.push_back(sc);
                }
                if (!closed)
                    diagnostics.push_back({ Severity::Error, "SQ102", vm, filePath, tokLine, tokCol, "Unterminated asset literal" });
                emit(TokKind::AssetLit, std::move(val));
                continue;
            }

            // Verbatim string @"..."
            if (c == '@' && peek(1) == '"')
            {
                advance(); advance();
                std::string val;
                bool closed = false;
                while (i < src.size())
                {
                    char sc = advance();
                    if (sc == '"')
                    {
                        if (peek() == '"') { val.push_back(advance()); }
                        else { closed = true; break; }
                    }
                    else val.push_back(sc);
                }
                if (!closed)
                    diagnostics.push_back({ Severity::Error, "SQ102", vm, filePath, tokLine, tokCol, "Unterminated verbatim string literal" });
                emit(TokKind::StringLit, std::move(val));
                continue;
            }

            // Standard string "..."
            if (c == '"')
            {
                advance();
                std::string val;
                bool closed = false;
                while (i < src.size())
                {
                    char sc = advance();
                    if (sc == '\\' && i < src.size())
                    {
                        val.push_back(sc);
                        val.push_back(advance());
                    }
                    else if (sc == '"') { closed = true; break; }
                    else if (sc == '\n') { break; }
                    else val.push_back(sc);
                }
                if (!closed)
                    diagnostics.push_back({ Severity::Error, "SQ102", vm, filePath, tokLine, tokCol, "Unterminated string literal" });
                emit(TokKind::StringLit, std::move(val));
                continue;
            }

            // Char literal 'a'
            if (c == '\'')
            {
                advance();
                std::string val;
                bool closed = false;
                while (i < src.size())
                {
                    char sc = advance();
                    if (sc == '\\' && i < src.size()) { val.push_back(sc); val.push_back(advance()); }
                    else if (sc == '\'') { closed = true; break; }
                    else if (sc == '\n') { break; }
                    else val.push_back(sc);
                }
                if (!closed)
                    diagnostics.push_back({ Severity::Error, "SQ102", vm, filePath, tokLine, tokCol, "Unterminated character literal" });
                emit(TokKind::CharLit, std::move(val));
                continue;
            }

            // Numbers (int, hex, float, leading dot .5)
            if (std::isdigit((unsigned char)c) || (c == '.' && std::isdigit((unsigned char)peek(1))))
            {
                std::string num;
                bool isFloat = false;
                if (c == '0' && (peek(1) == 'x' || peek(1) == 'X'))
                {
                    num.push_back(advance());
                    num.push_back(advance());
                    while (std::isxdigit((unsigned char)peek())) num.push_back(advance());
                }
                else
                {
                    while (std::isdigit((unsigned char)peek())) num.push_back(advance());
                    if (peek() == '.' && peek(1) != '.')
                    {
                        isFloat = true;
                        num.push_back(advance());
                        while (std::isdigit((unsigned char)peek())) num.push_back(advance());
                    }
                    if (peek() == 'e' || peek() == 'E')
                    {
                        isFloat = true;
                        num.push_back(advance());
                        if (peek() == '+' || peek() == '-') num.push_back(advance());
                        while (std::isdigit((unsigned char)peek())) num.push_back(advance());
                    }
                    if (peek() == 'f' || peek() == 'F')
                    {
                        isFloat = true;
                        num.push_back(advance());
                    }
                }
                emit(isFloat ? TokKind::FloatLit : TokKind::IntLit, std::move(num));
                continue;
            }

            // Identifiers & keywords
            if (std::isalpha((unsigned char)c) || c == '_')
            {
                std::string id;
                while (std::isalnum((unsigned char)peek()) || peek() == '_')
                    id.push_back(advance());
                auto it = kKeywords.find(id);
                if (it != kKeywords.end())
                    emit(it->second, std::move(id));
                else
                    emit(TokKind::Identifier, std::move(id));
                continue;
            }

            // Multi-char & single-char operators
            advance();
            switch (c)
            {
            case '(': emit(TokKind::LParen, "("); break;
            case ')': emit(TokKind::RParen, ")"); break;
            case '{': emit(TokKind::LBrace, "{"); break;
            case '}': emit(TokKind::RBrace, "}"); break;
            case '[': emit(TokKind::LBracket, "["); break;
            case ']': emit(TokKind::RBracket, "]"); break;
            case ';': emit(TokKind::Semicolon, ";"); break;
            case ',': emit(TokKind::Comma, ","); break;
            case '?': emit(TokKind::Question, "?"); break;
            case '~': emit(TokKind::BitNot, "~"); break;
            case '.':
                if (peek() == '.' && peek(1) == '.') { advance(); advance(); emit(TokKind::Ellipsis, "..."); }
                else emit(TokKind::Dot, ".");
                break;
            case ':':
                if (peek() == ':') { advance(); emit(TokKind::DoubleColon, "::"); }
                else emit(TokKind::Colon, ":");
                break;
            case '=':
                if (peek() == '=') { advance(); emit(TokKind::Eq, "=="); }
                else if (peek() == '>') { advance(); emit(TokKind::FatArrow, "=>"); }
                else emit(TokKind::Assign, "=");
                break;
            case '!':
                if (peek() == '=') { advance(); emit(TokKind::NotEq, "!="); }
                else emit(TokKind::LogNot, "!");
                break;
            case '<':
                if (peek() == '-') { advance(); emit(TokKind::NewSlot, "<-"); }
                else if (peek() == '=' && peek(1) == '>') { advance(); advance(); emit(TokKind::Spaceship, "<=>"); }
                else if (peek() == '=') { advance(); emit(TokKind::LtEq, "<="); }
                else if (peek() == '<')
                {
                    advance();
                    if (peek() == '=') { advance(); emit(TokKind::ShlAssign, "<<="); }
                    else emit(TokKind::Shl, "<<");
                }
                else emit(TokKind::Lt, "<");
                break;
            case '>':
                if (peek() == '=') { advance(); emit(TokKind::GtEq, ">="); }
                else if (peek() == '>')
                {
                    advance();
                    if (peek() == '>')
                    {
                        advance();
                        if (peek() == '=') { advance(); emit(TokKind::UShrAssign, ">>>="); }
                        else emit(TokKind::UShr, ">>>");
                    }
                    else if (peek() == '=') { advance(); emit(TokKind::ShrAssign, ">>="); }
                    else emit(TokKind::Shr, ">>");
                }
                else emit(TokKind::Gt, ">");
                break;
            case '+':
                if (peek() == '+') { advance(); emit(TokKind::PlusPlus, "++"); }
                else if (peek() == '=') { advance(); emit(TokKind::PlusAssign, "+="); }
                else emit(TokKind::Plus, "+");
                break;
            case '-':
                if (peek() == '-') { advance(); emit(TokKind::MinusMinus, "--"); }
                else if (peek() == '=') { advance(); emit(TokKind::MinusAssign, "-="); }
                else if (peek() == '>') { advance(); emit(TokKind::Arrow, "->"); }
                else emit(TokKind::Minus, "-");
                break;
            case '*':
                if (peek() == '=') { advance(); emit(TokKind::MulAssign, "*="); }
                else emit(TokKind::Star, "*");
                break;
            case '/':
                if (peek() == '=') { advance(); emit(TokKind::DivAssign, "/="); }
                else emit(TokKind::Slash, "/");
                break;
            case '%':
                if (peek() == '=') { advance(); emit(TokKind::ModAssign, "%="); }
                else emit(TokKind::Percent, "%");
                break;
            case '&':
                if (peek() == '&') { advance(); emit(TokKind::LogAnd, "&&"); }
                else if (peek() == '=') { advance(); emit(TokKind::AndAssign, "&="); }
                else emit(TokKind::BitAnd, "&");
                break;
            case '|':
                if (peek() == '|') { advance(); emit(TokKind::LogOr, "||"); }
                else if (peek() == '=') { advance(); emit(TokKind::OrAssign, "|="); }
                else emit(TokKind::BitOr, "|");
                break;
            case '^':
                if (peek() == '=') { advance(); emit(TokKind::XorAssign, "^="); }
                else emit(TokKind::BitXor, "^");
                break;
            default:
                diagnostics.push_back({ Severity::Error, "SQ100", vm, filePath, tokLine, tokCol,
                    std::string("Unexpected character '") + c + "'" });
                break;
            }
        }

        tokens.push_back({ TokKind::Eof, "", line, col, sawNewline });
        return tokens;
    }
}
