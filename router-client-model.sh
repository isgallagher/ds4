# router-client-model.sh — the model name the client actually sends. Sourced by the
# router tools that probe the agent's own name (start-router.sh, router-redeploy.sh,
# router-live.sh, router-acceptance.sh): a probe under another model's name makes the
# router evict the session's child, and the session then answers 400 (measured
# 2026-12-15: P1 probed qwen3.8-flash-next-reasoner while the session ran
# deepseek-v4.1-flash, and the redeploy receipt read failed-agent-name).
#
# PI_MODEL is what the running session was launched with (a shell the agent spawns
# inherits it); pi's settings.json .defaultModel is what a fresh session will ask for.
# Neither is guessed from a model list: the failure this guards is a name mismatch, not
# a load failure.
#
# Written without a pipeline. `jq ... | { read -r m; ... return 0; }` returns from the
# SUBSHELL, not the function, so the function then printed its fallback as well --
# measured 2026-12-15 with PI_MODEL unset and .defaultModel = qwen4-35b-a3b: the probe
# name read qwen4-35b-a3bqwen3.8-flash-next-reasoner and the router answered 400.
client_model() {
    if [ -n "${PI_MODEL:-}" ]; then printf '%s' "$PI_MODEL"; return 0; fi
    local f="$HOME/.pi/agent/settings.json" m=""
    if [ -f "$f" ]; then
        m=$(jq -r '.defaultModel // empty' "$f" 2>/dev/null) || m=""
    fi
    if [ -n "$m" ]; then printf '%s' "$m"; return 0; fi
    printf 'qwen3.8-flash-next-reasoner'
}
