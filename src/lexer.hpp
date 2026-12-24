#pragma once
#include "diagnostic.hpp"
#include <string>
#include <vector>

namespace sqc
{
    enum class TokKind
    {
        Eof = 0,
        Identifier,
        IntLit,
        FloatLit,
        StringLit,
        AssetLit,   // $"..."
        CharLit,

        // Keywords
        KwGlobal,
        KwFunction,
        KwStruct,
        KwEnum,
        KwConst,
        KwTypedef,
        KwLocal,
        KwIf,
        KwElse,
        KwFor,
        KwForeach,
        KwWhile,
        KwDo,
        KwSwitch,
        KwCase,
        KwDefault,
        KwBreak,
        KwContinue,
        KwReturn,
        KwYield,
        KwTry,
        KwCatch,
        KwThrow,
        KwIn,
        KwInstanceof,
        KwTypeof,
        KwDelete,
        KwClone,
        KwClass,
        KwExtends,
        KwConstructor,
        KwStatic,
        KwTrue,
        KwFalse,
        KwNull,
        KwUntyped,
        KwGlobalizeAll,
        KwGlobalizeTyped,
        KwExpect,
        KwOrnull,
        KwFunctionref,
        KwThread,
        KwWaitthread,
        KwWaitthreadsolo,
        KwDelaythread,
        KwWait,
        KwDelegate,
        KwUnreachable,
        KwStructdef,

        // Punctuation & Operators
        LParen,     // (
        RParen,     // )
        LBrace,     // {
        RBrace,     // }
        LBracket,   // [
        RBracket,   // ]
        Semicolon,  // ;
        Comma,      // ,
        Dot,        // .
        Ellipsis,   // ...
        Colon,      // :
        DoubleColon,// ::
        Question,   // ?
        Assign,     // =
        NewSlot,    // <-
        PlusAssign, // +=
        MinusAssign,// -=
        MulAssign,  // *=
        DivAssign,  // /=
        ModAssign,  // %=
        AndAssign,  // &=
        OrAssign,   // |=
        XorAssign,  // ^=
        ShlAssign,  // <<=
        ShrAssign,  // >>=
        UShrAssign, // >>>=
        Plus,       // +
        Minus,      // -
        Star,       // *
        Slash,      // /
        Percent,    // %
        PlusPlus,   // ++
        MinusMinus, // --
        Eq,         // ==
        NotEq,      // !=
        Lt,         // <
        LtEq,       // <=
        Gt,         // >
        GtEq,       // >=
        Spaceship,  // <=>
        LogAnd,     // &&
        LogOr,      // ||
        LogNot,     // !
        BitAnd,     // &
        BitOr,      // |
        BitXor,     // ^
        BitNot,     // ~
        Shl,        // <<
        Shr,        // >>
        UShr,       // >>>
        Arrow,      // ->
        FatArrow,   // =>
    };

    struct Token
    {
        TokKind kind = TokKind::Eof;
        std::string text;
        int line = 1;
        int col = 1;
        bool precededByNewline = false;
    };

    std::vector<Token> LexSquirrel(
        const std::string& source,
        const std::string& filePath,
        VMKind vm,
        std::vector<Diagnostic>& diagnostics
    );

    const char* TokKindName(TokKind k);
}
