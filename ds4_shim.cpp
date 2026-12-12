// ds4_shim.cpp — the only thing we author for REQ-11 (ADR-004).
//
// One executable, two modes:
//   router mode — llama.cpp's router, unchanged. We call their llama_server().
//   child mode  — the same executable, spawned by that router (it spawns its own
//                 executable: bin_path = get_server_exec_path(),
//                 tools/server/server-models.cpp:442). We do NOT load a model. We
//                 translate the preset argv they rendered into the env our own
//                 launcher understands, run that launcher as our child, answer the
//                 router's state channel on stdout, and exit on its stdin command.
//
// Why it wraps the launcher instead of building argv here: the launcher owns every
// guard this box has learned (wired-limit warning, the KV-directory/frame check,
// the binary-verification and the CHECK=1 seam gate) and it builds argv in one
// place. Duplicating that argv in C is a second owner of the same facts, which is
// the defect class this project has already paid for twice. (REQ-12: our machinery
// goes in new files; the launcher stays the single owner of the flags.)
//
// Build: see build-router.sh. It needs the pinned llama.cpp checkout for
// server-common.h — the state names and the command prefixes are read from that
// header, never copied here (gap G3: a rename upstream must break this build).
//
// Copyright (c) 2026 The ds4.c authors — our file. It links llama.cpp (MIT,
// Copyright (c) 2023-2026 The ggml authors) as a library.

#include "server-common.h"

#include <atomic>
#include <cstdarg>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

int llama_server(int argc, char ** argv);

namespace {

std::atomic<pid_t> g_child{-1};
std::atomic<bool>  g_stop_requested{false};

// the ds4 table row for one model name: the launcher to run and the env to run it with
struct model_row {
    std::string launcher;
    std::vector<std::string> env;  // "KEY=VALUE"
    bool found = false;
};

void logmsg(const char * fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "[shim] ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
    va_end(ap);
}

void tell_router(const std::string & state, const json & payload) {
    std::printf("%s%s\n", CMD_CHILD_TO_ROUTER_STATE,
                json{{"state", state}, {"payload", payload}}.dump().c_str());
    std::fflush(stdout);
}

// the table: `<name> <launcher> [KEY=VALUE ...]`, '#' comments. It is the ds4 half of
// the config — the preset INI cannot carry a ds4 key (common/preset.cpp:328 refuses
// any key llama.cpp does not define), so budgets, KV directories and the per-model
// instance lock live here (design §9.2).
model_row lookup_row(const std::string & name) {
    model_row row;
    const char * path = std::getenv("DS4_ROUTER_TABLE");
    std::string file = path ? path : (std::string(DS4_SHIM_DEFAULT_TABLE));
    FILE * f = std::fopen(file.c_str(), "r");
    if (f == nullptr) {
        logmsg("no model table at %s: %s", file.c_str(), std::strerror(errno));
        return row;
    }
    char buf[2048];
    while (std::fgets(buf, sizeof(buf), f) != nullptr) {
        std::string line(buf);
        size_t hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
        // split on whitespace
        std::vector<std::string> tok;
        size_t i = 0;
        while (i < line.size()) {
            while (i < line.size() && isspace((unsigned char)line[i])) i++;
            size_t j = i;
            while (j < line.size() && !isspace((unsigned char)line[j])) j++;
            if (j > i) tok.emplace_back(line.substr(i, j - i));
            i = j;
        }
        if (tok.size() < 2 || tok[0] != name) continue;
        row.found    = true;
        row.launcher = tok[1];
        for (size_t k = 2; k < tok.size(); k++) row.env.push_back(tok[k]);
        break;
    }
    std::fclose(f);
    return row;
}

// pull one flag's value out of the argv the router rendered for us
std::string flag_value(const std::vector<std::string> & argv, const std::string & flag) {
    for (size_t i = 0; i + 1 < argv.size(); i++) {
        if (argv[i] == flag) return argv[i + 1];
    }
    return "";
}

void on_signal(int sig) {
    (void)sig;
    g_stop_requested = true;
}

void terminate_child(const char * why) {
    pid_t pid = g_child.load();
    if (pid <= 0) return;
    logmsg("%s: sending SIGTERM to pid %d so it writes its shutdown checkpoint", why, (int)pid);
    kill(pid, SIGTERM);
}

// child mode: run the launcher, answer the router, stay the parent until one of us ends
int child_mode(int argc, char ** argv, const char * router_port) {
    std::vector<std::string> args(argv, argv + argc);
    const std::string alias  = flag_value(args, "--alias");
    const std::string port   = flag_value(args, "--port");
    const std::string host   = flag_value(args, "--host");
    const std::string model  = flag_value(args, "--model");
    // the context the INI declares. Measured 2026-12-11: `update_args` renders every
    // preset key the router does not own, so a section with `ctx-size` reaches the child
    // as `--ctx-size <n>` (router log: `--ctx-size 524288`). It must become CTX= or the
    // launcher's own default wins and the router advertises a context the engine does
    // not run — the model card lies to every client, and the KV budget is sized wrong.
    const std::string ctx    = flag_value(args, "--ctx-size");

    if (alias.empty() || port.empty()) {
        logmsg("the router gave us no --alias/--port (alias='%s' port='%s')", alias.c_str(), port.c_str());
        return 1;
    }
    model_row row = lookup_row(alias);
    if (!row.found) {
        // REQ-12: a name with no ds4 row is a config error on this box, not a model we
        // can guess our way through. Exit non-zero and let the router report the failure.
        logmsg("no ds4 row for model name='%s' — add it to the model table", alias.c_str());
        return 1;
    }
    logmsg("child mode: router_port=%s name=%s port=%s host=%s ctx=%s launcher=%s",
           router_port, alias.c_str(), port.c_str(), host.c_str(),
           ctx.empty() ? "(launcher default)" : ctx.c_str(), row.launcher.c_str());

    // the env the launcher reads. PORT/HOST come from the router (it forces the child to
    // bind loopback and picks an ephemeral port), so the child is unreachable except
    // through the router — gap G6. Everything else is the table's.
    std::vector<std::string> env = row.env;
    env.push_back("PORT=" + port);
    if (!host.empty()) env.push_back("HOST=" + host);
    if (!model.empty() && model != "unknown") env.push_back("MODEL=" + model);
    if (!ctx.empty()) env.push_back("CTX=" + ctx);
    env.push_back("DS4_LOCK_FILE=" + std::string(DS4_SHIM_STATE_DIR) + "/" + alias + ".lock");
    env.push_back("DS4_MODEL_NAME=" + alias);
    for (const auto & kv : env) {
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        setenv(kv.substr(0, eq).c_str(), kv.c_str() + eq + 1, 1);
    }

    int pipefd[2];
    if (pipe(pipefd) != 0) {
        logmsg("pipe() failed: %s", std::strerror(errno));
        return 1;
    }

    // stdin is a pipe: the child reads stdin to EOF, so it must not inherit our own
    // command channel to the router. Give it /dev/null.
    int devnull = open("/dev/null", O_RDONLY);

    pid_t pid = fork();
    if (pid < 0) {
        logmsg("fork() failed: %s", std::strerror(errno));
        return 1;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        close(pipefd[1]);
        execl("/bin/sh", "sh", row.launcher.c_str(), (char *)nullptr);
        std::fprintf(stderr, "[shim] exec %s failed: %s\n", row.launcher.c_str(), std::strerror(errno));
        _exit(127);
    }
    close(pipefd[1]);
    if (devnull >= 0) close(devnull);
    g_child = pid;

    std::signal(SIGTERM, on_signal);
    std::signal(SIGINT, on_signal);

    tell_router(server_state_to_str(SERVER_STATE_LOADING), json{{"progress", 0}});

    // The router reads our stdout, so the child's output goes two places: to our stderr
    // (the router keeps a ring of it, and it is the only log a ds4 child gets — gap G8)
    // and scanned for the one line that means "serving".
    const std::string ready_needle = "ds4-server: listening on http://";
    std::string line;
    bool ready = false;
    bool child_done = false;
    int status = 0;

    while (!child_done) {
        struct pollfd pfds[2];
        pfds[0] = { pipefd[0], POLLIN, 0 };
        pfds[1] = { STDIN_FILENO, POLLIN, 0 };
        int pr = poll(pfds, 2, 200);

        if (pr > 0 && (pfds[0].revents & (POLLIN | POLLHUP))) {
            char buf[4096];
            ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n > 0) {
                line.append(buf, (size_t)n);
                size_t nl;
                while ((nl = line.find('\n')) != std::string::npos) {
                    std::string one = line.substr(0, nl);
                    line.erase(0, nl + 1);
                    std::fprintf(stderr, "%s\n", one.c_str());
                    std::fflush(stderr);
                    if (!ready && one.find(ready_needle) != std::string::npos) {
                        ready = true;
                        // The key names here are the router's, not ours, and the first
                        // version of this block got them wrong. It sent "modalities":
                        // {input,output}, and the router only reads
                        // loaded_info.architecture.{input_modalities,output_modalities}
                        // (server-models.cpp:1673-1691), so the card it served named our
                        // picture model text-only. Measured 2026-12-11 through a live
                        // router: input_modalities ["text"] for qwen3.8-flash-next.
                        json info = {
                            {"model_path",  model},
                            {"model_alias", alias},
                            {"architecture", {
                                {"input_modalities",  json::array({"text", "image"})},
                                {"output_modalities", json::array({"text"})},
                            }},
                        };
                        // Their own GGUF reader cannot parse our files: on this box it logs
                        // "tensor 'per_layer_token_embd.weight' has offset 74868770080,
                        // expected 74868746752" and leaves n_ctx_train at 0, and the card
                        // then carries no context_length at all (server-models.cpp:2534).
                        // The INI declares the context and the router handed it to us as
                        // --ctx-size, so we put the number back. It merges only keys the
                        // card lacks (:2569), so this fills a hole and never overwrites.
                        // A NUMBER, not the string --ctx-size gave us: their own field is
                        // uint32_t n_ctx_train (:2533) and a client does arithmetic on it.
                        // The first version of this line shipped a quoted "524288" and a
                        // probe of the live card caught it (`type str`).
                        if (!ctx.empty()) {
                            try {
                                info["context_length"] = std::stoul(ctx);
                            } catch (const std::exception &) {
                                logmsg("--ctx-size '%s' is not a number — the card keeps "
                                       "no context_length", ctx.c_str());
                            }
                        }
                        // no "memory" field on purpose: a ds4 child's residency is invisible
                        // to --models-memory-margin (gap G5), so we do not pretend otherwise
                        tell_router(server_state_to_str(SERVER_STATE_READY), info);
                        logmsg("model name=%s is serving on port %s", alias.c_str(), port.c_str());
                    }
                }
            } else if (n == 0) {
                close(pipefd[0]);
                pfds[0].fd = -1;
            }
        }

        // the router's exit command, or its death (EOF), both arrive on our stdin
        if (pr > 0 && (pfds[1].revents & (POLLIN | POLLHUP))) {
            char cbuf[512];
            ssize_t n = read(STDIN_FILENO, cbuf, sizeof(cbuf) - 1);
            if (n > 0) {
                cbuf[n] = '\0';
                if (std::strstr(cbuf, CMD_ROUTER_TO_CHILD_EXIT) != nullptr) {
                    terminate_child("router asked for exit");
                    g_stop_requested = true;
                }
            } else if (n == 0 || (n < 0 && errno != EINTR)) {
                // llama.cpp's own child calls exit(1) here (server-common.cpp:2546-2549).
                // For a ds4 child that would skip the shutdown checkpoint the engine writes
                // on SIGTERM, so we shut it down properly instead (gap G7's rule).
                terminate_child("EOF on the router channel");
                g_stop_requested = true;
            }
        }

        if (g_stop_requested && !child_done) {
            // keep draining while it drains and writes its checkpoint
        }

        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            child_done = true;
            status     = st;
        }
    }

    // flush whatever the child printed at the end
    if (!line.empty()) {
        std::fprintf(stderr, "%s\n", line.c_str());
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    logmsg("model name=%s exited status=%d (was_ready=%d)", alias.c_str(), code, (int)ready);
    // exit 0 on a graceful stop, whatever the reason: a non-zero exit marks the model
    // failed in the router (server-models.h:121) and the next request pays an error
    // before it retries the load (gap G7).
    if (g_stop_requested) return 0;
    return code;
}

}  // namespace

int main(int argc, char ** argv) {
    const char * router_port = std::getenv(SERVER_ENV_ROUTER_PORT);
    if (router_port != nullptr) {
        return child_mode(argc, argv, router_port);
    }
    return llama_server(argc, argv);
}
