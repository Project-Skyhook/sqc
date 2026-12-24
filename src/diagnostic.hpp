#pragma once
#include <string>
#include <vector>

namespace sqc
{
    enum class VMKind
    {
        SERVER = 0,
        CLIENT = 1,
        UI     = 2
    };

    inline const char* VMName(VMKind vm)
    {
        switch (vm)
        {
        case VMKind::SERVER: return "SERVER";
        case VMKind::CLIENT: return "CLIENT";
        case VMKind::UI:     return "UI";
        }
        return "UNKNOWN";
    }

    inline const char* VMLowerName(VMKind vm)
    {
        switch (vm)
        {
        case VMKind::SERVER: return "server";
        case VMKind::CLIENT: return "client";
        case VMKind::UI:     return "ui";
        }
        return "unknown";
    }

    enum class Severity
    {
        Error,
        Warning,
        Note
    };

    inline const char* SeverityName(Severity s)
    {
        switch (s)
        {
        case Severity::Error:   return "error";
        case Severity::Warning: return "warning";
        case Severity::Note:    return "note";
        }
        return "error";
    }

    struct Diagnostic
    {
        Severity severity = Severity::Error;
        std::string code;
        VMKind vm = VMKind::SERVER;
        std::string file;
        int line = 0;
        int col = 0;
        std::string message;
    };
}
