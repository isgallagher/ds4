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
// Until 2026-12-14 this file wrapped a launcher instead of building argv, and the reason
// written here was right at the time: the launcher owned every guard this box has learned
// (wired-limit warning, the KV-directory/frame check, the binary verification, the CHECK=1
// seam gate) and duplicating argv in C would have been a second owner of the same facts.
// That premise expired when start-model.sh made the row the only place a per-model value
// lives — at which point the script held no facts a family needs, only flags, and the owner
// ruled it out of the serving path ("we don't need launchers, we have the router and the
// service"). So: a row that names `ds4-server` is served by the FAMILIES table below and
// the guards came with it; a row that names a script still runs the script. What keeps the
// two from diverging is not care, it is ./router-shim-seam.sh — it diffs this file's argv
// against the `exec:` line the launcher printed on this box and hands the result to the
// real binary. (REQ-12: our machinery goes in new files; the flags now have ONE owner per
// model, and for a script-served model that owner is still the script.)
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
#include <cctype>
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
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <dirent.h>
#include <netdb.h>
#include <unistd.h>

int llama_server(int argc, char ** argv);

namespace {

std::atomic<pid_t> g_child{-1};
std::atomic<bool>  g_stop_requested{false};

// the ds4 table row for one model name: the launcher to run and the env to run it with
struct model_row {
    std::string launcher;
    std::vector<std::string> env;      // "KEY=VALUE" on this model's own row
    std::vector<std::string> defaults; // "KEY=VALUE" from the table's [*] service row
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

// KEY=VALUE -> the process env, in order, last write wins. Two callers, and the ORDER
// between them is the rule: the row first (so the shim's own guards and the argv builder
// see the row), the router-derived values second (so PORT/HOST cannot be overridden).
void apply_env(const std::vector<std::string> & kv) {
    for (const auto & e : kv) {
        size_t eq = e.find('=');
        if (eq == std::string::npos) continue;
        setenv(e.substr(0, eq).c_str(), e.c_str() + eq + 1, 1);
    }
}

// single-quote a word for the shell, for the dry run's argv line. macOS printf has no %q
// (that is a glibc extension), and the gate that consumes this line round-trips it through
// bash, so the quoting has to be ours.
std::string shell_quote(const std::string & s) {
    if (s.empty()) return "''";
    bool safe = true;
    for (char c : s) {
        if (!(isalnum((unsigned char)c) || strchr("@%+=:,./-_", c))) { safe = false; break; }
    }
    if (safe) return s;
    std::string out = "'";
    for (char c : s) { if (c == '\'') out += "'\\''"; else out += c; }
    return out + "'";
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
//
// A row whose first token is `[*]` is the SERVICE-LEVEL default: its KEY=VALUE pairs apply
// to every model and the model's own row overrides what it repeats. Same idiom as the INI's
// `[*]` section, and the reason it exists is his ruling of 2026-12-15: the idle unload is
// one timeout for the service (15 minutes), not a value to re-type per model — "i want it to
// auto unload after a timeout that is configurable from the service level". The model rows
// stay the place for values that are genuinely per-model (the store budget, the weights
// floor), and the default row is the place for the ones that are not.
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
        if (tok.size() < 2) continue;
        if (tok[0] == "[*]") {
            // the default row: collected on every pass, so its position in the file does
            // not matter, and a table without one simply has no defaults
            for (size_t k = 1; k < tok.size(); k++) row.defaults.push_back(tok[k]);
            continue;
        }
        if (tok[0] != name) continue;
        row.found    = true;
        row.launcher = tok[1];
        for (size_t k = 2; k < tok.size(); k++) row.env.push_back(tok[k]);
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

// ---------------------------------------------------------------------------
// Step 3 (owner ruling 2026-12-14: "we don't need launchers, we have the router and the
// service"). A row whose launcher is `ds4-server` is served WITHOUT a script: this file
// builds the engine's argv and execs the engine. A row that names a shell script keeps
// the old behaviour, which is how the two older models stay on the launchers that are
// proven for them until this path is proven on theirs (his order: "get v4.1 working first
// then port the other two over after it's proven").
//
// What the table below holds is only what a family needs and the INI cannot say:
//   * the rope frame — it is part of the store directory name, and the startup sweep
//     deletes every checkpoint whose frame is not the runner's (ds4_kvstore.c), so a
//     wrong default here destroys data rather than degrading a run;
//   * the flags that follow from the architecture (streamed vs resident, MTP, the rung
//     ladder) rather than from this box.
// Everything per-box — the store budget, the weights floor, the idle timer, the log
// level — stays on the row, where the shim already setenv's it (design §9.2).
//
// Only families proven on this box are listed. A `ds4-server` row whose model matches
// nothing here is a REFUSAL with the name of the missing family, never a guess: the
// launcher this replaces refused on the same rule (start-model.sh's family case).
// ---------------------------------------------------------------------------
struct family {
    const char * needle;    // substring of the model file name that selects the family
    const char * name;
    const char * yarn;      // default DS4_QWEN4_YARN_FACTOR; nullptr = native (1.0)
    uint32_t     native_ctx; // the model's own depth: a ctx above it needs yarn > 1
    bool         streaming; // --ssd-streaming: the main weights do not fit the wired limit
    bool         mtp;       // --mtp
    int          continued; // --kv-cache-continued-interval-tokens, 0 = the ladder is off
    int          mtp_draft; // --mtp-draft N when > 0
    bool         mtp_timing;// --mtp-timing
};

const family FAMILIES[] = {
    // docs/MODELS.md for one 128 GB Mac: "use SSD streaming" — 152 GiB of main weights
    // against an 118,784 MB wired limit. The expert cache stays AUTOMATIC (no
    // --ssd-streaming-cache-experts): the engine sizes it from the model, the graph and
    // the backend working set, and measured 2026-12-14 23:08 that plan chose 73.51 GiB of
    // dynamic cache and 100.53 GiB total against the wired limit. No MTP, no ladder: a
    // rung on a streamed model writes the whole payload while the frontier checkpoint
    // already carries it.
    { "DeepSeek-V4.1-Flash", "DeepSeek V4.1 Flash", nullptr, 1048576u, true, false, 0, 0, false },
    // Qwen3.8-Flash-Next: resident (69.73 GiB of weights fit the wired limit), MTP with
    // draft 2, and the 524288 profile runs YaRN 2.0 — the frame yarn2 the store directory
    // already names. The ladder is on at 131072 as the 512k launcher set it.
    { "Qwen3.8-Flash-Next", "Qwen3.8-Flash-Next", "2.0", 262144u, false, true, 131072, 2, true },
    // Qwen4-35B-A3B: 105.9 GiB BF16 weights, streamed from SSD; MTP on; native 1M frame;
    // the ladder off (the launcher set CONTINUED=0).
    { "Qwen4-35B-A3B", "Qwen4-35B-A3B", nullptr, 1048576u, true, true, 0, 0, false },
};

/* The effective YaRN factor: the row's DS4_QWEN4_YARN_FACTOR (the KEY=VALUE columns are
 * setenv'd by apply_env) or the family's default.  The frame is derived from it the way
 * the launchers derived theirs (start-qwen38-512k.sh:193, start-model.sh's KV_FRAME):
 * yarn%g above 1.0, native otherwise.  The frame is part of the store directory name and
 * the startup sweep deletes every checkpoint whose frame is not its own, so a wrong
 * frame destroys a store rather than degrading a run. */
std::string family_yarn(const family & fam) {
    std::string y = env_value("DS4_QWEN4_YARN_FACTOR");
    if (y.empty() && fam.yarn != nullptr) y = fam.yarn;
    return y;
}
double parse_yarn(const std::string & y) {
    if (y.empty()) return 1.0;
    const double f = std::strtod(y.c_str(), nullptr);
    return f > 0.0 ? f : 1.0;
}
std::string family_frame(const family & fam) {
    const double f = parse_yarn(family_yarn(fam));
    if (f > 1.0) { char buf[32]; snprintf(buf, sizeof(buf), "yarn%g", f); return buf; }
    return "native";
}

const family * find_family(const std::string & model) {
    for (const auto & f : FAMILIES) {
        if (model.find(f.needle) != std::string::npos) return &f;
    }
    return nullptr;
}

// for the refusal message: a name with no row cannot be guessed, and it must say what IS
// supported so the next person adds the right thing
std::string family_list() {
    std::string out;
    for (const auto & f : FAMILIES) { if (!out.empty()) out += ", "; out += f.name; }
    return out;
}

std::string basename_of(const std::string & path) {
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

const char * home_or_empty() {
    const char * h = std::getenv("HOME");
    return h == nullptr ? "" : h;
}

// the engine to exec. The order is the launcher's own (start-qwen38-512k.sh:431,
// start-qwen4-35b-1m.sh:194) and it is not cosmetic: the profile's prod pointer is what
// ./router-redeploy.sh cuts over, and measured 2026-12-12 a router child that resolved
// ./ds4-server instead of the pointer made the box serve the repo build while the pointer
// said something else (docs/CUTOVER.md, fixed in c3a3862). A row that names no profile
// has no pointer yet, and the fallback line below is loud on purpose.
std::string resolve_engine(const std::string & home) {
    std::string bin = env_value("DS4_BIN");
    if (!bin.empty()) return bin;
    const std::string profile = env_value("PROFILE");
    if (!profile.empty()) {
        std::string ptr = home + "/.ds4/serve/" + profile + "/prod";
        if (access(ptr.c_str(), X_OK) == 0) return ptr;
        logmsg("PROFILE=%s has no usable pointer at %s — falling back to the repo build. "
               "The cutover tool governs the pointer, so a model served this way is NOT "
               "the binary LAST.json names. Seed it with: ./ds4srv install", profile.c_str(), ptr.c_str());
    }
    return home + "/repos/ds4/ds4-server";
}

// the store directory: per model, context and rope frame. Byte-identical to the
// launcher's derivation (start-model.sh's KV_DIR_DEFAULT), because a store directory is
// not a name you can change casually — the frame is checked against every file in it.
std::string derive_kv_dir(const std::string & home, const std::string & model,
                          const std::string & ctx, const family & fam) {
    std::string slug = basename_of(model);
    const std::string gguf = ".gguf";
    if (slug.size() > gguf.size() && slug.compare(slug.size() - gguf.size(), gguf.size(), gguf) == 0)
        slug = slug.substr(0, slug.size() - gguf.size());
    return home + "/.ds4/kv/" + slug + "-" + ctx + "-" + family_frame(fam);
}

// the argv the engine runs with, in the launcher's own order. The gate for this function
// is ./router-shim-seam.sh, which diffs it against the `exec:` line the launcher printed
// on the live box and then feeds it to the real binary behind a held lock.
std::vector<std::string> build_engine_argv(const std::string & bin, const std::string & model,
                                           const std::string & ctx, const std::string & port,
                                           const std::string & host, std::string vision,
                                           const family & fam, const std::string & kv_dir) {
    const int sessions   = env_int("SESSIONS", 1);
    const int kv_gb      = env_int("KV_GB", 32);
    /* The rung ladder's interval: a row knob, defaulting to the family's value (0 =
     * off).  Owner, 2026-12-16: "it should also do the previous checkpoint method of
     * creating on every X prefill tokens as well" — a rung is a checkpoint written
     * inside a turn at every X prefill tokens, and it is family-agnostic
     * (kv_cache_store_rung).  On a streamed family without compartments the rung is
     * a whole-payload file, so the value is per-box, not a property of the family. */
    const int continued  = env_int("CONTINUED", fam.continued);
    const int min_tokens = env_int("KV_MIN_TOKENS", 4096);
    const int cold_max   = env_int("KV_COLD_MAX", ctx.empty() ? 0 : std::atoi(ctx.c_str()));
    const int chunk      = env_int("PREFILL_CHUNK", 8192);
    const int tool_ids   = env_int("TOOL_IDS", 32768);
    const int sessions_n = sessions >= 1 ? sessions : 1;
    const std::string log_level  = env_value("LOG_LEVEL").empty() ? std::string("info") : env_value("LOG_LEVEL");
    const std::string evict      = env_value("EVICT").empty() ? std::string("read") : env_value("EVICT");

    std::vector<std::string> a;
    a.push_back(bin);
    a.push_back("--ctx");            a.push_back(ctx);
    a.push_back("-m");               a.push_back(model);
    a.push_back("--port");           a.push_back(port);
    if (!host.empty()) { a.push_back("--host"); a.push_back(host); }
    a.push_back("--cors");
    a.push_back("--batched-session"); a.push_back(std::to_string(sessions_n));
    if (fam.mtp) {
        a.push_back("--mtp");
        if (fam.mtp_timing) a.push_back("--mtp-timing");
        if (fam.mtp_draft > 0) {
            a.push_back("--mtp-draft");
            a.push_back(std::to_string(fam.mtp_draft));
        }
    }
    if (fam.streaming) a.push_back("--ssd-streaming");
    const std::string cache_experts = env_value("CACHE_EXPERTS");
    if (!cache_experts.empty()) { a.push_back("--ssd-streaming-cache-experts"); a.push_back(cache_experts); }
    if (!env_value("WARM").empty()) a.push_back("--warm-weights");
    if (!vision.empty()) { a.push_back("--vision"); a.push_back(vision); }
    const std::string think = env_value("THINK");
    if (!think.empty()) { a.push_back("--think-level"); a.push_back(think); }
    a.push_back("--prefill-chunk");          a.push_back(std::to_string(chunk));
    a.push_back("--tool-memory-max-ids");    a.push_back(std::to_string(tool_ids));
    a.push_back("--log-level");              a.push_back(log_level);
    a.push_back("--kv-disk-dir");            a.push_back(kv_dir);
    a.push_back("--kv-disk-space-mb");       a.push_back(std::to_string(kv_gb * 1024));
    a.push_back("--kv-cache-min-tokens");    a.push_back(std::to_string(min_tokens));
    a.push_back("--kv-cache-cold-max-tokens"); a.push_back(std::to_string(cold_max));
    a.push_back("--kv-cache-continued-interval-tokens"); a.push_back(std::to_string(continued));
    a.push_back("--kv-cache-reject-different-quant");
    a.push_back("--kv-cache-evict-order=" + evict);
    /* The engine reads the YaRN factor from DS4_QWEN4_YARN_FACTOR (ds4.c:7384); the
     * launchers exported it, so the shim does the same when the family runs one. */
    const std::string yarn = family_yarn(fam);
    if (parse_yarn(yarn) > 1.0) setenv("DS4_QWEN4_YARN_FACTOR", yarn.c_str(), 1);
    return a;
}

// The guards the launcher owned, ported, each one a failure this box has already had.
// They run AFTER the dry run and BEFORE the fork, so a refusal is a refusal to start a
// process and never a half-started child.
bool engine_guards(const std::vector<std::string> & argv, const std::string & bin,
                   const std::string & model, const std::string & kv_dir,
                   const std::string & kv_dir_default, long long kv_gb) {
    struct stat st;
    if (stat(bin.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        logmsg("refusing: no engine at %s — run ./build.sh, or point the row at the profile "
               "pointer with PROFILE=<job>", bin.c_str());
        return false;
    }
    // an ad-hoc signature that went invalid makes the kernel kill the child on exec, so
    // the launcher checked this and the router only reported the child as failed (build
    // contract: codesign -v silent). /usr/bin/codesign, by absolute path: the child runs
    // with an inherited PATH we do not control.
    pid_t cs = fork();
    if (cs == 0) {
        const char * prog = "/usr/bin/codesign";
        std::vector<char *> cargv = { (char *)prog, (char *)"-v", (char *)bin.c_str(),
                                      (char *)"--verbose=2", (char *)nullptr };
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        execv(prog, cargv.data());
        _exit(127);
    }
    int cst = 0;
    if (cs < 0 || waitpid(cs, &cst, 0) < 0 || !WIFEXITED(cst) || WEXITSTATUS(cst) != 0) {
        logmsg("refusing: %s does not verify (codesign -v is not silent)", bin.c_str());
        return false;
    }
    // iogpu.wired_limit_mb resets on every reboot, and a streamed load under the default
    // limit fails deep in the load rather than at the door.
    const int wired_min = env_int("WIRED_MIN_MB", 110000);
    if (wired_min > 0) {
        long long mb = 0; size_t len = sizeof(mb);
        if (sysctlbyname("iogpu.wired_limit_mb", &mb, &len, nullptr, 0) == 0) {
            if (mb < (long long)wired_min) {
                logmsg("refusing: iogpu.wired_limit_mb is %lld, below the %d this model needs. "
                       "It resets on every reboot: sudo sysctl iogpu.wired_limit_mb=118784", mb, wired_min);
                return false;
            }
        } else {
            logmsg("note: iogpu.wired_limit_mb is not readable here (%s) — the wired guard is skipped",
                   std::strerror(errno));
        }
    }
    // A model over 250 GiB streams from the same volume as the store, so the store must
    // not take the space the file's page cache needs (start-model.sh's free-disk gate).
    if (stat(model.c_str(), &st) == 0 && st.st_size > 250LL * 1024 * 1024 * 1024) {
        struct statfs sf;
        const char * home = std::getenv("HOME");
        if (home != nullptr && statfs(home, &sf) == 0) {
            const long long free_gb = (long long)sf.f_bavail * sf.f_bsize / (1024LL * 1024 * 1024);
            const long long want_gb = kv_gb + 60;
            if (free_gb < want_gb) {
                logmsg("refusing: KV_GB=%lld and only %lld GiB free at $HOME — this model streams "
                       "from that same volume and wants %lld GiB of room", kv_gb, free_gb, want_gb);
                return false;
            }
        }
    }
    // A KV_DIR that is not this run's directory means two frames in one directory, and the
    // startup sweep then deletes the other frame's checkpoints (ds4_kvstore.c).
    if (kv_dir != kv_dir_default && kv_dir.rfind(std::string(home_or_empty()) + "/.ds4/kv/", 0) == 0) {
        logmsg("refusing: KV_DIR=%s is not this run's store directory (%s). Leave KV_DIR unset, "
               "or point it outside ~/.ds4/kv for a deliberate experiment.",
               kv_dir.c_str(), basename_of(kv_dir_default).c_str());
        return false;
    }
    if (argv.empty()) { logmsg("internal: empty argv built"); return false; }
    return true;
}

// G36 — the free-space guard for EVERY row, not only the engine rows. Until 2026-12-15
// this question lived inside engine_guards and therefore ran only for a row that names
// ds4-server; the two launcher rows (qwen3.8, qwen4) depended on whatever their own
// scripts checked. It is G34's corrected question: can THIS model's declared budget
// (KV_GB) still be reached from the space free now? The bytes its store already holds
// count against the budget; only the remainder has to fit in free space. Measured
// 2026-12-15: qwen3.8's KV_GB=240 exceeds the 199 GiB free, and that is fine because its
// store already holds 240 GiB of the budget — a refusal on the raw comparison would
// refuse a full, working store (the rule G34 first proposed and then corrected).
//
// The store directory is derived from the model and the context: <slug>-<ctx>-<frame>,
// where the frame suffix is the family's or the launcher's, so a prefix match
// <slug>-<ctx>-* covers both. An engine row passes the directory it computed exactly,
// because a KV_DIR override points outside the root and the prefix would miss it.
static long long dir_bytes(const std::string & dir) {
    DIR *d = opendir(dir.c_str());
    if (d == nullptr) return 0;
    long long total = 0;
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.' &&
            (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0'))) continue;
        struct stat st;
        const std::string f = dir + "/" + e->d_name;
        if (stat(f.c_str(), &st) == 0 && S_ISREG(st.st_mode)) total += (long long)st.st_size;
    }
    closedir(d);
    return total;
}

static long long prefix_bytes(const std::string & root, const std::string & prefix) {
    DIR *d = opendir(root.c_str());
    if (d == nullptr) return 0;
    long long total = 0;
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        const std::string name = e->d_name;
        if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0)
            total += dir_bytes(root + "/" + name);
    }
    closedir(d);
    return total;
}

bool free_space_guard(const std::string & alias, const std::string & model,
                      const std::string & ctx, const std::string & known_dir, long long kv_gb) {
    const std::string home = home_or_empty();
    if (home.empty()) return true;
    struct statfs sf;
    if (statfs(home.c_str(), &sf) != 0) {
        logmsg("note: free space at %s is not readable (%s) — the free-space guard is skipped",
               home.c_str(), std::strerror(errno));
        return true;
    }
    const long long free_gb = (long long)sf.f_bavail * sf.f_bsize / (1024LL * 1024 * 1024);
    long long held = 0;
    std::string where;
    if (!known_dir.empty()) {
        where = known_dir;
        held = dir_bytes(known_dir);
    } else if (!ctx.empty() && !model.empty() && model != "unknown") {
        std::string slug = basename_of(model);
        const std::string gguf = ".gguf";
        if (slug.size() > gguf.size() &&
            slug.compare(slug.size() - gguf.size(), gguf.size(), gguf) == 0)
            slug = slug.substr(0, slug.size() - gguf.size());
        const std::string root = home + "/.ds4/kv";
        const std::string prefix = slug + "-" + ctx + "-";
        where = root + "/" + prefix + "*";
        held = prefix_bytes(root, prefix);
    } else {
        logmsg("note: name=%s has no ctx-size, so its store directory cannot be named — the free-space guard is skipped",
               alias.c_str());
        return true;
    }
    const long long held_gb = held / (1024LL * 1024 * 1024);
    const long long headroom = kv_gb > held_gb ? kv_gb - held_gb : 0;
    if (headroom > free_gb) {
        logmsg("refusing: name=%s declares KV_GB=%lld and its store at %s already holds %lld GiB, "
               "so %lld GiB more is needed and only %lld GiB is free — this store cannot reach its "
               "budget on this volume (G36)",
               alias.c_str(), kv_gb, where.c_str(), held_gb, headroom, free_gb);
        return false;
    }
    return true;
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
    std::string mmproj = flag_value(args, "--mmproj");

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
    // The row's knobs go into THIS process first, and the order is a fix, not a style
    // choice. Measured 2026-12-14 with a row of WEIGHTS_MIN_GB=999999 against a 25 KB file:
    // the shipped shim went straight to the fork, because the weights gate read
    // WEIGHTS_MIN_GB out of the process env and nothing had applied the row yet — so R6's
    // floor was inert for every router child since 2026-12-12, and FETCH=1/FETCH_TARGET
    // with it (the SELFTEST armed them by exporting them, which is the stub that proves the
    // argument list and not that the row works). The same reading happens below in
    // build_engine_argv (KV_GB, SESSIONS), so a late apply would have given every model the
    // default 32 GiB store.
    //
    // defaults first, then the row: the service row says what every model gets, the model
    // says what differs. PORT/HOST arrive later still and outrank both, because the router
    // assigns them.
    apply_env(row.defaults);
    apply_env(row.env);

    // Step 3: does this row name the engine, or a script? A basename of ds4-server means
    // the shim owns the argv; anything else keeps today's behaviour of running the script.
    const bool engine_mode = basename_of(row.launcher) == "ds4-server";
    std::string engine_bin, kv_dir, kv_dir_default, family_name;
    const family * fam = nullptr;
    std::vector<std::string> engine_argv;
    if (engine_mode) {
        fam = find_family(model);
        if (fam == nullptr) {
            logmsg("refusing: name=%s has a ds4-server row but model=%s matches no family this "
                   "build has flags for (%s). Name the family in ds4_shim.cpp's FAMILIES, or "
                   "point the row at a launcher script.",
                   alias.c_str(), model.c_str(), family_list().c_str());
            return 1;
        }
        family_name = fam->name;
        engine_bin  = row.launcher.find('/') != std::string::npos
                        ? row.launcher                     // an absolute path from the row
                        : resolve_engine(std::string(home_or_empty()));
        kv_dir_default = derive_kv_dir(std::string(home_or_empty()), model, ctx, *fam);
        const std::string kv_override = env_value("KV_DIR");
        kv_dir = kv_override.empty() ? kv_dir_default : kv_override;
        if (ctx.empty()) {
            logmsg("refusing: name=%s has no --ctx-size from the INI, and the store directory "
                   "name carries the context — there is no safe default", alias.c_str());
            return 1;
        }
        /* The rope frame and the context must agree (start-qwen38-512k.sh:229-235): a ctx
         * above the model's native depth needs a yarn factor, and a yarn factor at a
         * native ctx writes a foreign rotary frame into the store. */
        {
            const double ctx_f = std::strtod(ctx.c_str(), nullptr);
            const double yarn_f = parse_yarn(family_yarn(*fam));
            if (ctx_f > (double)fam->native_ctx && yarn_f <= 1.0) {
                logmsg("refusing: name=%s ctx %s > native %u with yarn %.1f — would silently "
                       "degrade past the native depth",
                       alias.c_str(), ctx.c_str(), fam->native_ctx, yarn_f);
                return 1;
            }
            if (ctx_f <= (double)fam->native_ctx && yarn_f > 1.0) {
                logmsg("refusing: name=%s ctx %s is native but yarn %.1f > 1 — that writes a "
                       "foreign rotary frame into %s",
                       alias.c_str(), ctx.c_str(), yarn_f, kv_dir.c_str());
                return 1;
            }
        }
        if (mmproj.empty() == false && access(mmproj.c_str(), R_OK) != 0) {
            logmsg("note: vision file %s is not readable — serving text only", mmproj.c_str());
            mmproj.clear();
        }
        engine_argv = build_engine_argv(engine_bin, model, ctx, port, host, mmproj, *fam, kv_dir);
    }

    logmsg("child mode: router_port=%s name=%s port=%s host=%s ctx=%s vision=%s %s",
           router_port, alias.c_str(), port.c_str(), host.c_str(),
           ctx.empty() ? "(launcher default)" : ctx.c_str(),
           mmproj.empty() ? "(none)" : mmproj.c_str(),
           engine_mode ? ("engine=" + engine_bin + " family=" + family_name).c_str()
                       : ("launcher=" + row.launcher).c_str());

    // The shim's seam gate. Everything the router needs to know about a model is decided
    // in the twenty lines below — which launcher, which env, which weights floor — and
    // none of it was observable without starting a load, which on this box means unmapping
    // the model that answers the agent (measured 2026-12-14: an unverified launcher gate
    // printed SEAM OK having run no binary at all). So DS4_SHIM_DRY_RUN=1 prints the
    // resolved row and the exact env, then exits BEFORE the weights gate and before any
    // fork: read-only, no fetch, no child, no model touched.
    if (std::getenv("DS4_SHIM_DRY_RUN") != nullptr) {
        printf("shim dry run: name=%s\n", alias.c_str());
        printf("  mode       %s\n", engine_mode ? "engine (no script)" : "launcher");
        printf("  launcher   %s\n", row.launcher.c_str());
        if (engine_mode) {
            printf("  family     %s (frame %s, streaming %d, mtp %d, ladder %d)\n",
                   family_name.c_str(), family_frame(*fam).c_str(), (int)fam->streaming, (int)fam->mtp, fam->continued);
            printf("  engine     %s\n", engine_bin.c_str());
            printf("  kv store   %s\n", kv_dir.c_str());
            // ONE line, shell-quoted, in exec order: ./router-shim-seam.sh captures it,
            // diffs it against the `exec:` line the launcher printed on the live box, and
            // feeds it to the real binary behind a held lock. Quoted so a path with a space
            // survives the round trip.
            printf("  argv       ");
            for (const auto & a : engine_argv) printf("%s ", shell_quote(a).c_str());
            printf("\n");
        }
        printf("  model      %s\n", model.empty() ? "(unset)" : model.c_str());
        printf("  ctx        %s\n", ctx.empty() ? "(launcher default)" : ctx.c_str());
        printf("  mmproj     %s -> VISION_FILE\n", mmproj.empty() ? "(none)" : mmproj.c_str());
        printf("  table env  ");
        for (const auto & kv : row.defaults) printf("%s ", kv.c_str());
        printf("| ");
        for (const auto & kv : row.env) printf("%s ", kv.c_str());
        printf("\n");
        // what the child actually gets, after the service row and the model row are merged,
        // for the knobs a human tunes: printed because "which value won" is the question
        // every one of these three sessions ended up asking by hand
        printf("  effective  IDLE_UNLOAD_MIN=%d KV_GB=%d SESSIONS=%d WEIGHTS_MIN_GB=%d\n",
               env_int("IDLE_UNLOAD_MIN", 0), env_int("KV_GB", 32), env_int("SESSIONS", 1),
               env_int("WEIGHTS_MIN_GB", 0));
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

    // the env the child runs with. PORT/HOST come from the router (it forces the child to
    // bind loopback and picks an ephemeral port), so the child is unreachable except
    // through the router — gap G6. The row's own knobs were applied above, before the
    // guards and the argv build, so only the router-derived values are pushed here.
    std::vector<std::string> env;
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
    apply_env(env);

    // G36 — the free-space guard runs for EVERY row, engine or script. Before 2026-12-15 it
    // ran only inside engine_guards, which is engine rows only; the two launcher rows
    // depended on whatever their own scripts checked. Before the fork, so a refusal is a
    // refusal to start a process.
    if (!free_space_guard(alias, model, ctx, engine_mode ? kv_dir : std::string(),
                          env_int("KV_GB", 32))) {
        return 1;
    }

    // The engine path: the guards the launcher owned, then exec the engine. A refusal here
    // is before the fork, so the router sees a child that never started rather than one
    // that died after mapping weights.
    if (engine_mode && !engine_guards(engine_argv, engine_bin, model, kv_dir, kv_dir_default,
                                      env_int("KV_GB", 32))) {
        return 1;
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
        if (engine_mode) {
            std::vector<char *> cargv;
            for (auto & a : engine_argv) cargv.push_back(const_cast<char *>(a.c_str()));
            cargv.push_back(nullptr);
            // no execvpe: PATH is not ours to trust, and engine_bin is an absolute path by
            // construction (the row, the pointer, or $HOME/repos/ds4/ds4-server)
            execv(engine_argv[0].c_str(), cargv.data());
            std::fprintf(stderr, "[shim] exec %s failed: %s\n", engine_argv[0].c_str(), std::strerror(errno));
            _exit(127);
        }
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
        // PER CHILD, and that is the ruling, not an accident of the code (owner,
        // 2026-12-15): "so each child gets unloaded after it's been idle for 15 minutes. so
        // if we only have 1 model loaded, there's only one timer." — and earlier the same
        // morning, "we could have multiple models loaded (we dont because we don't have th
        // ram available) but someone else using this could. so it should be per child".
        // The clock is this child's own requests_in_flight, so a model busy on one name
        // neither holds nor releases another model's slot, and the number of timers on a box
        // equals the number of loaded models. On this box --models-max 1 means one child,
        // which is why the per-child and the cumulative reading agreed here until his
        // question made someone write it down; per-child is the rule that stays true on a
        // box with the RAM for several.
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
