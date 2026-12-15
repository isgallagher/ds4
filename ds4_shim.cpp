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
#include <sys/socket.h>
#include <sys/stat.h>
#include <netdb.h>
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

// an integer knob from the environment — the ds4 table's KEY=VALUE columns are setenv'd
// before the launcher runs, so the shim reads the same row it hands to the launcher.
std::string env_value(const char * name) {
    const char * v = std::getenv(name);
    return v == nullptr ? std::string() : std::string(v);
}

int env_int(const char * name, int def) {
    const char * v = std::getenv(name);
    if (v == nullptr || v[0] == '\0') return def;
    char * end = nullptr;
    long n = std::strtol(v, &end, 10);
    if (end == v || n < 0) return def;
    return (int)n;
}

// R4 (design §9.5): the child's own activity signal. The engine answers GET /status with
// requests_in_flight — jobs queued or running, which is the only honest idle test, since
// measured 2026-12-12 the CONNECTION gauge behind the router sits at 2 forever (llama.cpp
// keeps its socket to the child parked, and a parked socket is not work). The router
// reports only whether a model is LOADED, and this shim is not a proxy — the router talks
// to the child directly (§9.6) — so the engine is the one place that knows.
// Returns the count, or -1 when the child did not answer.
//
// A failed read MUST be read as busy by the caller: a supervision bug is not allowed to
// unload a model that is serving a turn. Every probe is bounded by a poll timeout, so
// this can never stall the loop that reads the child's stdout.
int child_requests_in_flight(const std::string & host, const std::string & port) {
    struct addrinfo hints, * res = nullptr;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || res == nullptr) return -1;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0) {
        struct pollfd w = { fd, POLLOUT, 0 };
        if (poll(&w, 1, 1000) <= 0) { close(fd); return -1; }
        int err = 0; socklen_t len = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) { close(fd); return -1; }
    }
    const std::string req = "GET /status HTTP/1.0\r\nHost: " + host + "\r\n\r\n";
    size_t off = 0;
    while (off < req.size()) {
        ssize_t n = send(fd, req.data() + off, req.size() - off, 0);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd w = { fd, POLLOUT, 0 };
                if (poll(&w, 1, 1000) <= 0) { close(fd); return -1; }
                continue;
            }
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    std::string body;
    char buf[1024];
    for (int guard = 0; guard < 16; guard++) {
        struct pollfd r = { fd, POLLIN, 0 };
        if (poll(&r, 1, 1000) <= 0) break;
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        body.append(buf, (size_t)n);
        if (body.find('}') != std::string::npos) break;
    }
    close(fd);
    size_t brace = body.find('{');
    if (brace == std::string::npos) return -1;
    try {
        json j = json::parse(body.substr(brace));
        if (j.contains("requests_in_flight") && j["requests_in_flight"].is_number_integer()) {
            return j["requests_in_flight"].get<int>();
        }
    } catch (const std::exception &) {
        // a truncated or non-JSON answer is a failed read, which the caller reads as busy
    }
    return -1;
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
    // C, the owner's ruling of 2026-12-14: the INI speaks llama.cpp's vocabulary and
    // THIS file translates it. `mmproj = <file>` is llama.cpp's own key for the vision
    // encoder (common/arg.cpp:2565, {"-mm","--mmproj"}), and update_args renders every
    // preset option into the child's argv (server-models.cpp:353, preset.to_args) — the
    // same channel that already delivers --ctx-size above. ds4 calls the same file
    // --vision, so the translation lives here rather than in a per-model script, and the
    // model's encoder path exists in exactly one place: the INI entry.
    const std::string mmproj = flag_value(args, "--mmproj");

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
    logmsg("child mode: router_port=%s name=%s port=%s host=%s ctx=%s vision=%s launcher=%s",
           router_port, alias.c_str(), port.c_str(), host.c_str(),
           ctx.empty() ? "(launcher default)" : ctx.c_str(),
           mmproj.empty() ? "(none)" : mmproj.c_str(), row.launcher.c_str());

    // The shim's seam gate. Everything the router needs to know about a model is decided
    // in the twenty lines below — which launcher, which env, which weights floor — and
    // none of it was observable without starting a load, which on this box means unmapping
    // the model that answers the agent (measured 2026-12-14: an unverified launcher gate
    // printed SEAM OK having run no binary at all). So DS4_SHIM_DRY_RUN=1 prints the
    // resolved row and the exact env, then exits BEFORE the weights gate and before any
    // fork: read-only, no fetch, no child, no model touched.
    if (std::getenv("DS4_SHIM_DRY_RUN") != nullptr) {
        printf("shim dry run: name=%s\n", alias.c_str());
        printf("  launcher   %s\n", row.launcher.c_str());
        printf("  model      %s\n", model.empty() ? "(unset)" : model.c_str());
        printf("  ctx        %s\n", ctx.empty() ? "(launcher default)" : ctx.c_str());
        printf("  mmproj     %s -> VISION_FILE\n", mmproj.empty() ? "(none)" : mmproj.c_str());
        printf("  table env  ");
        for (const auto & kv : row.env) printf("%s ", kv.c_str());
        printf("\n");
        printf("  child env  PORT=%s HOST=%s MODEL=%s CTX=%s VISION_FILE=%s DS4_MODEL_NAME=%s\n",
               port.c_str(), host.empty() ? "(unset)" : host.c_str(),
               model.empty() ? "(unset)" : model.c_str(), ctx.empty() ? "(unset)" : ctx.c_str(),
               mmproj.empty() ? "(unset)" : mmproj.c_str(), alias.c_str());
        printf("  lock       %s/%s.lock\n", DS4_SHIM_STATE_DIR, alias.c_str());
        return 0;
    }

    // R6 (design §9.10): weights are the one thing a load cannot work around. The router
    // resolved the name, so the model is DECLARED — that does not mean this box has the
    // file. Absent or short weights are refused here, before the launcher hands a
    // nonexistent path to the engine, because the alternative is a child that dies on an
    // mmap error and a model the router marks failed for the wrong reason.
    //
    // The fetch is NOT armed by default, and that is a decision rather than an omission:
    // the largest target on this box is 105.91 GiB and it took 21 minutes to pull
    // (measured 2026-12-10), onto the same volume that holds the checkpoint stores, while
    // the box serves an agent. FETCH=1 in the ds4 table arms it, and the fetch runs ds4's
    // own download_model.sh — never llama.cpp's downloader — because the target list, the
    // expected size and the checksum are ds4's truth (REQ-12, ADR-007).
    if (!model.empty() && model != "unknown") {
        struct stat st;
        const long long min_bytes = (long long)env_int("WEIGHTS_MIN_GB", 0) * 1073741824LL;
        bool present = stat(model.c_str(), &st) == 0 && S_ISREG(st.st_mode)
                    && (long long)st.st_size > 0 && (long long)st.st_size >= min_bytes;
        if (!present) {
            long long have = (stat(model.c_str(), &st) == 0) ? (long long)st.st_size : 0;
            logmsg("weights missing or short for name=%s path=%s (have %lld bytes, want >= %lld) — WEIGHTS_MIN_GB=%d",
                   alias.c_str(), model.c_str(), have, min_bytes, env_int("WEIGHTS_MIN_GB", 0));
            if (env_int("FETCH", 0) == 0) {
                logmsg("refusing to load: the fetch is not armed for this model. Add FETCH=1 and FETCH_TARGET=<target> to its row in router/models.table, or fetch it by hand with ./download_model.sh <target> (design §9.10).");
                return 1;
            }
            const std::string target = env_value("FETCH_TARGET");
            if (target.empty()) {
                logmsg("FETCH=1 but no FETCH_TARGET on the row — refusing to guess which file to pull");
                return 1;
            }
            // Their state vocabulary, not ours: `downloading` is one of the five names the
            // router accepts on the stdout channel (server-common.h, gap G3), so the router
            // reports the model as downloading and waiters stay queued instead of failing.
            tell_router(server_state_to_str(SERVER_STATE_DOWNLOADING), json{{"progress", 0}, {"target", target}});
            // ds4's own downloader, resolved from HOME rather than a relative walk out of
            // the state directory — the repo location is this box's layout, and the table
            // can override it for any other.
            std::string script = env_value("DS4_DOWNLOAD_SCRIPT");
            if (script.empty()) {
                const char * home = std::getenv("HOME");
                if (home == nullptr) {
                    logmsg("no HOME and no DS4_DOWNLOAD_SCRIPT — cannot locate download_model.sh");
                    return 1;
                }
                script = std::string(home) + "/repos/ds4/download_model.sh";
            }
            logmsg("fetching target=%s through %s (the checksum and the size gate are its truth, not ours)",
                   target.c_str(), script.c_str());
            pid_t dpid = fork();
            if (dpid == 0) {
                execl("/bin/sh", "sh", script.c_str(), target.c_str(), (char *)nullptr);
                _exit(127);
            }
            int dst = 0;
            if (dpid < 0 || waitpid(dpid, &dst, 0) < 0 || !WIFEXITED(dst) || WEXITSTATUS(dst) != 0) {
                logmsg("download failed for target=%s — the model stays unloaded rather than starting on a partial file", target.c_str());
                return 1;
            }
            if (stat(model.c_str(), &st) != 0 || (long long)st.st_size < min_bytes) {
                logmsg("download reported success but the weights still do not match the gate — refusing to load");
                return 1;
            }
            logmsg("weights present after the fetch (%lld bytes) — continuing to load", (long long)st.st_size);
        }
    }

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
    // Pushed AFTER row.env on purpose: the env vector is applied in order with overwrite,
    // so the INI entry beats a stale VISION_FILE= left in the table row. The model
    // definition is the INI; the row is per-box knobs (budgets, idle timer, weights floor).
    if (!mmproj.empty()) env.push_back("VISION_FILE=" + mmproj);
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

    // R4 — idle unload (design §9.5, his #8). Declared per model in router/models.table as
    // IDLE_UNLOAD_MIN; unset or 0 means this child never unloads itself, so the behaviour
    // lives in one file with the rest of the ds4 knobs and never in someone's memory.
    // The mechanism is the shim's own clean exit: G7 measured on this box that a child
    // which exits 0 is marked `unloaded` with no `failed` flag and nothing respawns it, so
    // the next request re-claims the slot and loads again. Exit non-zero here and every
    // idle unload would read as a crash.
    const long idle_seconds = (long)env_int("IDLE_UNLOAD_MIN", 0) * 60;
    const std::string probe_host = host.empty() ? "127.0.0.1" : host;
    long idle_quiet = 0;   // seconds the child has reported zero requests in flight
    long tick_ms    = 0;   // the poll loop wakes every 200 ms; probe every 15 s
    if (idle_seconds > 0) {
        logmsg("idle unload armed: name=%s unloads after %lds with no request in flight",
               alias.c_str(), idle_seconds);
    }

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

        if (ready && idle_seconds > 0 && !g_stop_requested) {
            tick_ms += 200;
            if (tick_ms >= 15000) {
                tick_ms = 0;
                int inflight = child_requests_in_flight(probe_host, port);
                if (inflight > 0) {
                    if (idle_quiet > 0) logmsg("request in flight again (requests_in_flight=%d) — idle clock reset", inflight);
                    idle_quiet = 0;
                } else if (inflight == 0) {
                    idle_quiet += 15;
                    if (idle_quiet >= idle_seconds) {
                        logmsg("idle %lds with no request in flight — unloading name=%s: SIGTERM so the engine writes its shutdown checkpoint, then exit 0 so the router reads this as intended (R4)",
                               idle_quiet, alias.c_str());
                        terminate_child("idle unload");
                        g_stop_requested = true;
                    } else if (idle_quiet % 60 == 0) {
                        logmsg("idle %lds/%lds name=%s", idle_quiet, idle_seconds, alias.c_str());
                    }
                } else {
                    // the probe failed. Treat it as BUSY: an unload needs a positive
                    // reading of "no request in flight", never the absence of one.
                    if (idle_quiet > 0) logmsg("status probe failed for name=%s — idle clock reset", alias.c_str());
                    idle_quiet = 0;
                }
            }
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
    // DS4_SHIM_DRY_RUN=1 answers "which launcher, with which env" without starting
    // anything. It is decided HERE, before the router/child branch, because a gate must
    // make its own precondition: the first version put the check inside child_mode, so
    // running the dry run without LLAMA_SERVER_ROUTER_PORT fell through to llama_server()
    // with --model still on the argv — measured 2026-12-14, that opened the 340.6 GiB
    // DeepSeek GGUF beside the serving box and died on
    // `error loading model hyperparameters: key not found in model: deepseek41.context_length`.
    // Nothing was resident (the load failed at metadata), but a dry run that can load a
    // model is not a dry run.
    if (router_port == nullptr && std::getenv("DS4_SHIM_DRY_RUN") == nullptr) {
        return llama_server(argc, argv);
    }
    return child_mode(argc, argv, router_port != nullptr ? router_port : "dry-run");
}
