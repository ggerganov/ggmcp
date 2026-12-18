#include "config.hpp"
#include "net.hpp"
#include "server.hpp"
#include "tools.hpp"
#include "util.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace ggmcp {
namespace {

#ifdef _WIN32
volatile int g_stop = 0;
#else
volatile sig_atomic_t g_stop = 0;
#endif

#ifndef _WIN32
void handleSignal(int) { g_stop = 1; }
#else
BOOL WINAPI consoleHandler(DWORD eventType) {
    g_stop = 1;
    if (eventType == CTRL_CLOSE_EVENT || eventType == CTRL_LOGOFF_EVENT ||
        eventType == CTRL_SHUTDOWN_EVENT) {
        ExitProcess(0);
    }
    return TRUE;
}
#endif

struct ParseResult {
    bool ok = true;
    bool help = false;
    bool version = false;
    std::string error;
    Config config;
    std::string rootRaw;
    bool tokenEnvExplicit = false;
    std::string tokenEnvName = "GGMCP_TOKEN";
    bool tokenFileExplicit = false;
    std::string tokenFile;
    bool tokenStdinExplicit = false;
    int tokenSourceCount = 0;
};

void printUsage() {
    std::cout
        << "Usage: ggmcp [flags]\n\n"
        << "Flags:\n"
        << "  -h, --help                 print this usage with every flag and default, exit 0\n"
        << "      --version              print 'ggmcp <version>', exit 0\n"
        << "      --quiet                suppress the start-up banner (default: off)\n"
        << "      --host HOST            bind address (default: 0.0.0.0)\n"
        << "      --port N               bind port, 1-65535 (default: 9932)\n"
        << "      --endpoint PATH        JSON-RPC path; must start with '/' (default: /mcp)\n"
        << "      --session-policy P     lenient, strict or stateless (default: lenient)\n"
        << "      --instructions TEXT    initialize instructions (default: none)\n"
        << "      --alias ALIAS          tool prefix; empty for none (default: mcp)\n"
        << "      --no-file-tools        drop read, write and edit (default: off)\n"
        << "      --no-bash              drop bash (default: off)\n"
        << "      --fs-root PATH         file-tool root; an existing, readable directory (default: $HOME)\n"
        << "      --allow-outside-root   drop confinement (default: off)\n"
        << "      --require-token        require a bearer token (default: off)\n"
        << "      --token-env NAME       read the token from $NAME (default: GGMCP_TOKEN)\n"
        << "      --token-file PATH      read the token from a file (default: none)\n"
        << "      --token-stdin          read the token from the first line of stdin (default: off)\n"
        << "      --allow-origin ORIGIN  allowed origin; repeatable; * means any (default: any origin)\n"
        << "      --strict-origin        also accept the Host origin (default: off)\n"
        << "      --no-cors              send no CORS headers (default: off)\n";
}

bool parseInteger(const std::string& value, long long& out) {
    if (value.empty()) return false;
    size_t i = 0;
    bool negative = false;
    if (value[0] == '+' || value[0] == '-') {
        negative = value[0] == '-';
        i = 1;
    }
    if (i >= value.size()) return false;
    long long result = 0;
    for (; i < value.size(); ++i) {
        char c = value[i];
        if (c < '0' || c > '9') return false;
        result = result * 10 + (c - '0');
        if (result > 1000000000LL) return false;
    }
    out = negative ? -result : result;
    return true;
}

ParseResult parseArgs(int argc, char** argv) {
    ParseResult result;
    Config& cfg = result.config;
    bool rootSet = false;
    for (int i = 1; i < argc; ++i) {
        std::string token = argv[i];
        if (token.empty() || token[0] != '-') {
            result.ok = false;
            result.error = "unexpected argument '" + token + "'";
            return result;
        }
        std::string name = token;
        std::string inlineValue;
        bool hasInline = false;
        size_t eq = token.find('=');
        if (eq != std::string::npos) {
            name = token.substr(0, eq);
            inlineValue = token.substr(eq + 1);
            hasInline = true;
        }
        auto valueFor = [&](std::string& out, const std::string& flagName) -> bool {
            if (hasInline) {
                out = inlineValue;
                return true;
            }
            if (i + 1 >= argc) {
                result.ok = false;
                result.error = "missing value for " + flagName;
                return false;
            }
            out = argv[++i];
            return true;
        };
        auto rejectInline = [&](const std::string& flagName) -> bool {
            if (hasInline) {
                result.ok = false;
                result.error = flagName + " does not take a value";
                return false;
            }
            return true;
        };

        if (name == "-h" || name == "--help") {
            if (!rejectInline(name)) return result;
            result.help = true;
        } else if (name == "--version") {
            if (!rejectInline(name)) return result;
            result.version = true;
        } else if (name == "--quiet") {
            if (!rejectInline(name)) return result;
            cfg.quiet = true;
        } else if (name == "--host") {
            std::string value;
            if (!valueFor(value, name)) return result;
            if (value.empty()) {
                result.ok = false;
                result.error = "--host requires a non-empty address";
                return result;
            }
            cfg.host = value;
        } else if (name == "--port") {
            std::string value;
            if (!valueFor(value, name)) return result;
            long long port = 0;
            if (!parseInteger(value, port) || port < 1 || port > 65535) {
                result.ok = false;
                result.error = "--port must be an integer between 1 and 65535";
                return result;
            }
            cfg.port = static_cast<int>(port);
        } else if (name == "--endpoint") {
            std::string value;
            if (!valueFor(value, name)) return result;
            if (value.empty() || value[0] != '/') {
                result.ok = false;
                result.error = "--endpoint must start with '/'";
                return result;
            }
            cfg.endpoint = value;
        } else if (name == "--session-policy") {
            std::string value;
            if (!valueFor(value, name)) return result;
            if (value != "lenient" && value != "strict" && value != "stateless") {
                result.ok = false;
                result.error = "--session-policy must be lenient, strict or stateless";
                return result;
            }
            cfg.sessionPolicy = value;
        } else if (name == "--instructions") {
            std::string value;
            if (!valueFor(value, name)) return result;
            cfg.hasInstructions = true;
            cfg.instructions = value;
        } else if (name == "--alias") {
            std::string value;
            if (!valueFor(value, name)) return result;
            cfg.alias = value;
        } else if (name == "--no-file-tools") {
            if (!rejectInline(name)) return result;
            cfg.fileTools = false;
        } else if (name == "--no-bash") {
            if (!rejectInline(name)) return result;
            cfg.bash = false;
        } else if (name == "--fs-root") {
            std::string value;
            if (!valueFor(value, name)) return result;
            result.rootRaw = value;
            rootSet = true;
        } else if (name == "--allow-outside-root") {
            if (!rejectInline(name)) return result;
            cfg.allowOutsideRoot = true;
        } else if (name == "--require-token") {
            if (!rejectInline(name)) return result;
            cfg.requireToken = true;
        } else if (name == "--token-env") {
            std::string value;
            if (!valueFor(value, name)) return result;
            result.tokenEnvExplicit = true;
            result.tokenEnvName = value;
            ++result.tokenSourceCount;
        } else if (name == "--token-file") {
            std::string value;
            if (!valueFor(value, name)) return result;
            result.tokenFileExplicit = true;
            result.tokenFile = value;
            ++result.tokenSourceCount;
        } else if (name == "--token-stdin") {
            if (!rejectInline(name)) return result;
            result.tokenStdinExplicit = true;
            ++result.tokenSourceCount;
        } else if (name == "--allow-origin") {
            std::string value;
            if (!valueFor(value, name)) return result;
            cfg.allowOriginGiven = true;
            for (const std::string& part : split(value, ',')) {
                std::string origin = stripTrailingSlashes(trim(part));
                if (origin.empty()) {
                    result.ok = false;
                    result.error = "--allow-origin requires a non-empty origin";
                    return result;
                }
                cfg.allowOrigins.push_back(origin);
            }
        } else if (name == "--strict-origin") {
            if (!rejectInline(name)) return result;
            cfg.strictOrigin = true;
        } else if (name == "--no-cors") {
            if (!rejectInline(name)) return result;
            cfg.cors = false;
        } else {
            result.ok = false;
            result.error = "unknown flag '" + name + "'";
            return result;
        }
    }
    if (result.tokenSourceCount > 1) {
        result.ok = false;
        result.error = "exactly one token source may be given";
        return result;
    }
    if (!rootSet) result.rootRaw = homeDirectory();
    return result;
}

bool validateRoot(Config& cfg, const std::string& rootRaw, std::string& error) {
    if (rootRaw.empty()) {
        error = "cannot determine home directory";
        return false;
    }
    std::error_code ec;
    auto st = fs::status(rootRaw, ec);
    if (ec || st.type() != fs::file_type::directory) {
        error = "--fs-root '" + rootRaw + "' is not a directory";
        return false;
    }
#ifndef _WIN32
    if (::access(rootRaw.c_str(), R_OK | X_OK) != 0) {
        error = "--fs-root '" + rootRaw + "' is not readable";
        return false;
    }
#else
    {
        std::error_code readEc;
        std::filesystem::directory_iterator it(rootRaw, readEc);
        if (readEc) {
            error = "--fs-root '" + rootRaw + "' is not readable";
            return false;
        }
    }
#endif
    std::error_code absEc;
    fs::path absolute = fs::absolute(rootRaw, absEc);
    if (absEc) absolute = fs::path(rootRaw);
    cfg.rootDisplay = absolute.lexically_normal().string();
    if (!cfg.rootDisplay.empty() && cfg.rootDisplay.back() == '/' && cfg.rootDisplay != "/") {
        cfg.rootDisplay.pop_back();
    }
    std::error_code canonEc;
    fs::path canonical = fs::canonical(rootRaw, canonEc);
    if (canonEc) {
        error = "--fs-root '" + rootRaw + "' cannot be resolved";
        return false;
    }
    cfg.rootReal = canonical.string();
    return true;
}

bool loadToken(Config& cfg, ParseResult& parsed, std::string& error) {
    bool needToken = cfg.requireToken || parsed.tokenSourceCount > 0;
    if (!needToken) return true;
    std::string token;
    std::string sourceDesc;
    if (parsed.tokenFileExplicit) {
        std::ifstream in(parsed.tokenFile, std::ios::binary);
        if (!in) {
            error = "cannot read token file '" + parsed.tokenFile + "'";
            return false;
        }
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        token = trim(content);
        sourceDesc = "file " + parsed.tokenFile;
        if (token.empty()) {
            error = "token file '" + parsed.tokenFile + "' is empty";
            return false;
        }
    } else if (parsed.tokenStdinExplicit) {
        std::string line;
        if (!std::getline(std::cin, line)) {
            error = "cannot read token from stdin";
            return false;
        }
        token = trim(line);
        sourceDesc = "stdin";
        if (token.empty()) {
            error = "token from stdin is empty";
            return false;
        }
    } else {
        std::string envName = parsed.tokenEnvExplicit ? parsed.tokenEnvName : "GGMCP_TOKEN";
        const char* value = std::getenv(envName.c_str());
        if (!value) {
            error = "token environment variable '" + envName + "' is not set";
            return false;
        }
        token = trim(value);
        sourceDesc = "env " + envName;
        if (token.empty()) {
            error = "token environment variable '" + envName + "' is empty";
            return false;
        }
    }
    cfg.token = token;
    cfg.hasToken = true;
    cfg.tokenSourceGiven = true;
    cfg.tokenSourceDesc = sourceDesc;
    return true;
}

void printBanner(const Config& cfg, const Server& server) {
    std::cout << "ggmcp " << kVersion << "\n";
    std::cout << "listen: " << cfg.host << ":" << cfg.port << "\n";
    std::cout << "endpoint: " << cfg.endpoint << "\n";
    std::cout << "session policy: " << cfg.sessionPolicy << "\n";
    std::cout << "root: " << cfg.rootDisplay << " ("
              << (cfg.allowOutsideRoot ? "not confined" : "confined") << ")\n";
    std::cout << "file tools: " << (cfg.fileTools ? "enabled" : "disabled") << "\n";
    std::cout << "bash: " << (cfg.bash ? "enabled" : "disabled") << "\n";
    std::cout << "authorization: " << (cfg.requireToken ? "on" : "off");
    if (cfg.tokenSourceGiven) std::cout << " (source: " << cfg.tokenSourceDesc << ")";
    std::cout << "\n";
    std::cout << "alias: " << (cfg.alias.empty() ? "(none)" : cfg.alias) << "\n";
    std::cout << "instructions: "
              << (cfg.hasInstructions && !cfg.instructions.empty() ? cfg.instructions : "none")
              << "\n";
    std::cout << "tools: " << join(server.toolNames(), ", ") << "\n";
    std::cout.flush();
}

} // namespace
} // namespace ggmcp

int main(int argc, char** argv) {
    using namespace ggmcp;
    ParseResult parsed = parseArgs(argc, argv);
    if (!parsed.ok) {
        std::cerr << "ggmcp: " << parsed.error << "\n";
        return 2;
    }
    if (parsed.help) {
        printUsage();
        return 0;
    }
    if (parsed.version) {
        std::cout << "ggmcp " << kVersion << "\n";
        return 0;
    }
    Config& cfg = parsed.config;
    std::string error;
    if (!validateRoot(cfg, parsed.rootRaw, error)) {
        std::cerr << "ggmcp: " << error << "\n";
        return 2;
    }
    if (!loadToken(cfg, parsed, error)) {
        std::cerr << "ggmcp: " << error << "\n";
        return 2;
    }
    cfg.allowAnyOrigin = false;
    if (!cfg.allowOriginGiven && !cfg.strictOrigin) {
        cfg.allowAnyOrigin = true;
    } else {
        for (const std::string& origin : cfg.allowOrigins) {
            if (origin == "*") {
                cfg.allowAnyOrigin = true;
                break;
            }
        }
    }

    if (!initSockets()) {
        std::cerr << "ggmcp: cannot initialize sockets\n";
        return 2;
    }
    Socket listener = createListener(cfg.host, cfg.port, error);
    if (listener == kInvalidSocket) {
        std::cerr << "ggmcp: " << error << "\n";
        cleanupSockets();
        return 2;
    }

#ifndef _WIN32
    struct sigaction action{};
    action.sa_handler = handleSignal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    signal(SIGPIPE, SIG_IGN);
#else
    SetConsoleCtrlHandler(consoleHandler, TRUE);
#endif

    auto server = std::make_shared<Server>(cfg);
    if (!cfg.quiet) printBanner(cfg, *server);

    acceptLoop(
        listener,
        [server](Socket client, const std::string& peer) {
            try {
                server->handleConnection(client, peer);
            } catch (...) {
            }
            closeSocket(client);
        },
        []() { return g_stop != 0; });

    closeSocket(listener);
    cleanupSockets();
    return 0;
}
