#include <unistd.h>
#include <signal.h>

#include <cstdlib>
#include <string>
#include <vector>

#include "mcp.hpp"

using namespace e2e;

namespace {

void refuses(const std::vector<std::string>& args, const std::string& because) {
    Server server(free_port(), args, false, true);
    int code = -1;
    if (!server.exited(&code, 8000)) {
        throw Failure("ggmcp " + args.front() + " did not stop");
    }
    if (code != 2) {
        throw Failure("ggmcp " + args.front() + " exited " + std::to_string(code) + ", not 2\n" +
                      server.log());
    }
    CHECK_HAS(server.stderr_log(), "ggmcp:");
    CHECK_HAS(server.stderr_log(), because);
}

}  // namespace

E2E_CASE(flag_validation) {
    refuses({"--session-policy", "loose"}, "--session-policy");
    refuses({"--port", "not-a-port"}, "--port");
    refuses({"--port", "0"}, "--port");
    refuses({"--port", "70000"}, "--port");
    refuses({"--port"}, "needs a value");
    refuses({"--endpoint", "mcp"}, "--endpoint");
    refuses({"--endpoint", "/mcp/"}, "--endpoint");
    refuses({"--fs-root", "/no/such/directory/here"}, "--fs-root");
    refuses({"--fs-root", "/etc/hosts"}, "--fs-root");
    refuses({"--max-body", "nope"}, "--max-body");
    refuses({"--alias", "has space"}, "--alias");
    refuses({"--allow-origin"}, "--allow-origin");
    refuses({"--name", ""}, "--name");
    refuses({"--title", "two\nlines"}, "--title");
    refuses({"--host", ""}, "--host");
    refuses({"--no-such-flag"}, "unknown flag");
    refuses({"extra-argument"}, "unexpected argument");
}

E2E_CASE(help_and_version) {
    Server help(free_port(), {"--help"}, false);
    int code = -1;
    CHECK(help.exited(&code, 8000));
    CHECK_EQ(std::to_string(code), "0");
    const std::string text = help.log();
    CHECK_HAS(text, "Usage: ggmcp");
    CHECK_HAS(text, "--session-policy");
    CHECK_HAS(text, "default: 9932");
    CHECK_HAS(text, "default: /mcp");
    CHECK_HAS(text, "default: lenient");
    CHECK_HAS(text, "--allow-outside-root");
    CHECK_HAS(text, "--token-stdin");
    CHECK_HAS(text, "--no-cors");

    Server short_help(free_port(), {"-h"}, false);
    int short_code = -1;
    CHECK(short_help.exited(&short_code, 8000));
    CHECK_EQ(std::to_string(short_code), "0");

    Server version(free_port(), {"--version"}, false);
    int version_code = -1;
    CHECK(version.exited(&version_code, 8000));
    CHECK_EQ(std::to_string(version_code), "0");
    CHECK_HAS(version.log(), "ggmcp 0.");
}

E2E_CASE(an_unusable_root_is_fatal) {
    // A root that is not there is refused before anything is served.
    Server server(free_port(), {"--fs-root", "/no/such/directory/here"}, false);
    int code = -1;
    CHECK(server.exited(&code, 8000));
    CHECK_EQ(std::to_string(code), "2");
    CHECK_HAS(server.stderr_log(), "/no/such/directory/here");
}

E2E_CASE(a_signal_stops_the_process) {
    // SIGTERM and SIGINT each close the listener and leave 0 behind.
    Server term(free_port(), {"--quiet"});
    CHECK_STATUS(term.request(get("/health")), 200);
    term.send_signal(SIGTERM);
    int term_code = -1;
    CHECK(term.exited(&term_code, 5000));
    CHECK_EQ(std::to_string(term_code), "0");

    Server intr(free_port(), {"--quiet"});
    CHECK_STATUS(intr.request(get("/health")), 200);
    intr.send_signal(SIGINT);
    int intr_code = -1;
    CHECK(intr.exited(&intr_code, 5000));
    CHECK_EQ(std::to_string(intr_code), "0");
}

E2E_CASE(a_restart_over_a_used_socket_works) {
    // A listening socket leaves accepted connections behind in TIME_WAIT. Binding
    // the same port again must still work, and a port that is still serving must
    // not be taken at all.
    const int port = free_port();
    {
        Server first(port, {"--quiet"});
        Connection connection = first.connect();
        Call health = get("/health");
        health.connection = "keep-alive";
        CHECK_STATUS(connection.request(health), 200);
        connection.close();
    }

    Server again(port, {"--quiet"});
    CHECK_STATUS(again.request(get("/health")), 200);

    // and while it serves, a second instance on that port is refused
    Server third(port, {"--quiet"}, false);
    int code = -1;
    CHECK(third.exited(&code, 8000));
    CHECK_EQ(std::to_string(code), "2");
    CHECK_HAS(third.stderr_log(), "cannot bind");
}
