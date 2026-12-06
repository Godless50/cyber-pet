#!/usr/bin/env python3
"""Worst-case stack depth of the cp_harness public entry points.

Input: the GCC -fstack-usage / -fcallgraph-info=su files (*.ci) of the core sources (host or ESP-IDF
build). Every function's own frame comes from GCC; direct calls come from the call graph; indirect calls
(vtables, transport / stream / sink / clock callbacks, parser callbacks) are resolved by the explicit
table INDIRECT below - an indirect call site in a function that the table does not list fails the check,
so a new callback can not silently escape the bound. Platform code behind an indirect call (the HTTP
transport, the byte stream, the sink, the clock, the allocator) is a virtual node whose budget is given
on the command line; a transport's perform() re-enters the core through on_chunk / body_read, which is
modelled as an edge from the virtual node into the core callback.

Recursion: only cJSON recurses (parse / print / delete / duplicate); its depth is bounded by the
pre-check (cph_json_within_limits, depth <= --json-depth), so a recursive strongly connected component
costs (sum of its frames) x depth.

Fails (exit 1) when a single frame exceeds --max-frame, when an entry point's core stack (platform
budgets excluded) exceeds --max-core, or when an indirect call is not covered.
"""
import argparse
import os
import re
import sys

ENTRY_POINTS = [
    "cph_http1_post", "cph_harness_init", "cph_harness_ask", "cph_harness_ask_stream", "cph_harness_build_request",
    "cph_contract_parse", "cph_contract_parse_gated",
    "cph_stt_transcribe", "cph_tts_speak", "cph_tts_speak_ctx",
    "cph_stt_stream_open", "cph_stt_stream_feed", "cph_stt_stream_poll", "cph_stt_stream_finish",
    "cph_dialog_turn", "cph_dialog_turn_live", "cph_dialog_turn_stream", "cph_dialog_turn_live_stream",
    "cph_tts_ws_open", "cph_tts_ws_poll", "cph_tts_ws_finish",
    "cph_conn_connect", "cph_dns_pool_complete",
]

# caller (function name, GCC clone suffixes stripped) -> callees of its indirect calls.
# "@name" = platform virtual node; "@perform:cb1,cb2" = transport perform that calls back into cb1 / cb2.
# A perform costs the device transport (cph_http1 pool_post chain, core code, incl. the @stream budget)
# PLUS the callback chain (the callback runs on top of the transport frames) plus --perform (extra
# platform cost, 0 for the device transport).
CLOCK = "@clock"
INDIRECT = {
    "now_ms": [CLOCK], "dnow": [CLOCK], "ws_now": [CLOCK],
    "cph_harness_ask": [CLOCK], "cph_harness_ask_stream": [CLOCK],
    "answer_any": [CLOCK], "turn_rest": [CLOCK, "@user"], "turn_live": [CLOCK, "@user"],
    "forward_event": ["@user"],
    "run_attempt": [CLOCK, "@perform:", "anth_parse", "oai_parse"],
    "run_stream_attempt": [CLOCK, "@perform:stream_chunk,stream_idle", "anth_parse", "oai_parse"],
    "build_for": ["anth_build", "oai_build"],
    "stream_sse_event": ["anth_stream_event", "oai_stream_event"],
    "anth_stream_event": ["stream_text"], "oai_stream_event": ["stream_text"],
    "end_of_line": ["stream_sse_event"],
    "str_out": ["stream_speech_bytes"], "emit_prefix": ["stream_segment"],
    "stream_segment": [CLOCK, "speak_segment", "ws_segment", "@user"],
    "stream_idle": [CLOCK, "ws_idle"],
    "stream_text": [CLOCK],
    "match_name": ["action_name_u", "mood_name_u", "sfx_name_u"],
    "enum_string_schema": ["action_name_u", "mood_name_u", "sfx_name_u"],
    "cph_stt_build_request": ["dg_build"],
    "cph_tts_build_request": ["el_build"],
    "cph_stt_transcribe": [CLOCK, "@perform:body_pull", "dg_build", "dg_parse", "@user"],
    "body_pull": ["@user"],
    "cph_tts_speak": [CLOCK, "@perform:on_chunk", "el_build", "el_error", "@user"],
    "cph_tts_speak_ctx": [CLOCK, "@perform:on_chunk", "el_build", "el_error", "@user"],
    "sink_write": ["@user"],
    "cph_stt_stream_open": [CLOCK], "cph_stt_stream_feed": [CLOCK], "cph_stt_stream_poll": [CLOCK],
    "cph_stt_stream_finish": [CLOCK, "@user"], "send_text": [CLOCK],
    "cph_ws_abort": ["@stream"], "cph_ws_close": [CLOCK, "@stream"], "cph_ws_connect": [CLOCK, "@stream", "@rng"],
    "cph_ws_recv": [CLOCK], "cph_ws_send": [CLOCK], "recv_until": [CLOCK, "@stream", "read_gate"],
    "send_frame": ["@stream", "@rng"], "write_all": [CLOCK, "@stream"],
    # cph_http1 (the device transport): its callbacks (on_chunk / body_read) are accounted by @perform
    "fill": [CLOCK, "@stream"], "take": [], "deliver": ["@user"], "send_body": [], "cph_http1_close": ["@stream"],
    "cph_http1_post": [CLOCK, "@stream"], "exchange": [CLOCK, "@stream"], "pool_post": [],
    "cph_http1_pool_close": ["@stream"], "call_idle": [],
    # WebSocket TTS: streamed message bytes -> scanner -> base64 -> whole frames -> sink
    "cph_ws_parser_feed": ["on_ws_data"], "b64_char": ["deliver"], "out_flush": ["deliver"],
    "cph_tws_scan_finish": ["deliver"], "cph_tws_scan_feed": ["deliver"],
    "cph_tts_ws_poll": [CLOCK], "cph_tts_ws_open": [CLOCK], "cph_tts_ws_send_text": [CLOCK],
    "cph_tts_ws_finish": [CLOCK], "cph_tts_ws_close_unused": [CLOCK], "send_raw": [CLOCK],
    # sink contract (cph_audio.c): write / space / wait are application callbacks; the clock bounds waits
    "cph_sink_put": [CLOCK, "@user"], "flush_pending": [CLOCK], "read_gate": [CLOCK],
    # dialog turn stages: the clock is read for the turn cap (their callees are direct calls)
    "answer": [CLOCK], "answer_stream": [CLOCK], "turn_end": [CLOCK], "ws_failed": [CLOCK],
    "synth_segment": [CLOCK], "ws_segment": [CLOCK],
    # connect state machine (cph_conn.c): every platform operation (DNS start, socket, TLS step, wait,
    # pool lock) costs the byte-stream budget
    "cph_conn_connect": ["@stream"], "cph_conn_resolve": ["@stream"], "cph_dns_pool_complete": ["@stream"],
    "cph_dns_pool_host": ["@stream"],
    "pool_lock": ["@stream"], "pool_unlock": ["@stream"], "left_ms": [CLOCK, "@stream"], "fail": ["@stream"],
    "from_cache": [],
}
LIBC_HEAVY = {"snprintf", "vsnprintf", "sprintf", "strtod", "strtol", "strtoul", "sscanf", "printf", "fprintf"}
CJSON_ALLOC = "@alloc"  # every indirect call inside cJSON.c is a global_hooks allocate / deallocate / reallocate

NODE_RE = re.compile(r'node: \{ title: "([^"]+)" label: "([^"]*)"')
EDGE_RE = re.compile(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"')
BYTES_RE = re.compile(r"\\n(\d+) bytes \(([a-z,]+)\)")


def short(title):
    name = title.rsplit(":", 1)[-1]
    return re.sub(r"\.(part|isra|constprop|cold|lto_priv)\.\d+$", "", name).split(".")[0]


def load(ci_files):
    frames, edges, files = {}, {}, {}
    for path in ci_files:
        src_is_cjson = os.path.basename(path).startswith("cJSON")
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        for title, label in NODE_RE.findall(text):
            m = BYTES_RE.search(label)
            if m:
                name = short(title)
                # several static functions may share a name across files: keep the biggest frame
                frames[name] = max(frames.get(name, 0), int(m.group(1)))
                files[name] = "cjson" if src_is_cjson else files.get(name, "core")
        for src, dst in EDGE_RE.findall(text):
            s = short(src)
            edges.setdefault(s, set())
            if dst == "__indirect_call":
                edges[s].add("__indirect__cjson" if src_is_cjson else "__indirect__")
            elif short(dst) != s or src.rsplit(":", 1)[-1] == dst.rsplit(":", 1)[-1]:
                edges[s].add(short(dst))  # (a call from f into its own .part / .isra clone is not recursion)
    return frames, edges, files


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dirs", nargs="+", help="directories searched recursively for *.ci of the core sources")
    ap.add_argument("--max-frame", type=int, default=1024)
    ap.add_argument("--max-core", type=int, default=8192)
    ap.add_argument("--json-depth", type=int, default=13)
    ap.add_argument("--perform", type=int, default=0, help="budget of one transport perform (platform)")
    ap.add_argument("--stream", type=int, default=0, help="budget of one byte-stream call (platform)")
    ap.add_argument("--user", type=int, default=0, help="budget of an application callback (sink, read)")
    ap.add_argument("--clock", type=int, default=0)
    ap.add_argument("--rng", type=int, default=0)
    ap.add_argument("--alloc", type=int, default=0)
    ap.add_argument("--libc", type=int, default=0, help="budget of snprintf / strtod and friends")
    ap.add_argument("--only", default="", help="substring a .ci path must contain")
    a = ap.parse_args()
    ci = []
    for d in a.dirs:
        for root, _, names in os.walk(d):
            for n in names:
                if n.endswith(".ci") and a.only in os.path.join(root, n):
                    base = n.split(".")[0]
                    if base.startswith("cph_") and "esp" not in base or base == "cJSON":
                        ci.append(os.path.join(root, n))
    if not ci:
        print("stack_check: no .ci files found", file=sys.stderr)
        return 1
    frames, edges, files = load(ci)
    budgets = {"@perform": a.perform, "@stream": a.stream, "@user": a.user, "@clock": a.clock, "@rng": a.rng,
               "@alloc": a.alloc}
    ok = True
    # resolve indirect calls
    graph = {}
    for fn, outs in edges.items():
        g = set()
        for o in outs:
            if o == "__indirect__cjson":
                g.add(CJSON_ALLOC)
            elif o == "__indirect__":
                if fn not in INDIRECT:
                    print("stack_check: FAIL indirect call in %s is not covered by INDIRECT" % fn)
                    ok = False
                    continue
                for t in INDIRECT[fn]:
                    if t.startswith("@perform:"):
                        cbs = t.split(":", 1)[1]
                        node = "@perform[%s]" % cbs
                        graph[node] = set(x for x in cbs.split(",") if x)
                        g.add(node)
                    else:
                        g.add(t)
            else:
                g.add(o)
        graph[fn] = g

    def frame(n):
        if n in LIBC_HEAVY:
            return a.libc
        if n.startswith("@perform"):
            return a.perform  # extra; the transport chain itself is added in cost()
        if n.startswith("@"):
            return budgets[n]
        return frames.get(n, 0)

    def core_frame(n):
        return 0 if n.startswith("@") else frames.get(n, 0)

    # Tarjan SCC (iterative) to handle cJSON recursion
    index, low, onstack, stack, sccs, comp = {}, {}, set(), [], [], {}
    counter = [0]
    nodes = set(graph) | {x for v in graph.values() for x in v}

    def strong(v0):
        work = [(v0, iter(sorted(graph.get(v0, ()))))]
        index[v0] = low[v0] = counter[0]
        counter[0] += 1
        stack.append(v0)
        onstack.add(v0)
        while work:
            v, it = work[-1]
            advanced = False
            for w in it:
                if w not in index:
                    index[w] = low[w] = counter[0]
                    counter[0] += 1
                    stack.append(w)
                    onstack.add(w)
                    work.append((w, iter(sorted(graph.get(w, ())))))
                    advanced = True
                    break
                if w in onstack:
                    low[v] = min(low[v], index[w])
            if advanced:
                continue
            work.pop()
            if work:
                low[work[-1][0]] = min(low[work[-1][0]], low[v])
            if low[v] == index[v]:
                c = []
                while True:
                    w = stack.pop()
                    onstack.discard(w)
                    c.append(w)
                    if w == v:
                        break
                sccs.append(c)
                for w in c:
                    comp[w] = len(sccs) - 1

    for v in sorted(nodes):
        if v not in index:
            strong(v)
    recursive = [c for c in sccs if len(c) > 1 or any(x in graph.get(x, ()) for x in c)]
    for c in recursive:
        if any(files.get(x) != "cjson" for x in c):
            print("stack_check: FAIL recursion outside cJSON: %s" % ", ".join(sorted(c)))
            ok = False
    memo = {}

    def cost(ci_, fr):
        """(worst total, path) for SCC index ci_; fr = frame function."""
        key = (ci_, fr is core_frame)
        if key in memo:
            return memo[key]
        members = sccs[ci_]
        own = sum(fr(x) for x in members)
        if members in recursive:
            own *= a.json_depth
        tr_path = []
        if len(members) == 1 and members[0].startswith("@perform") and "pool_post" in comp:
            tr, tr_path = cost(comp["pool_post"], fr)
            own += tr
        best, best_path = 0, []
        for m in members:
            for w in graph.get(m, ()):
                cw = comp[w]
                if cw == ci_:
                    continue
                t, p = cost(cw, fr)
                if t > best:
                    best, best_path = t, p
        label = members[0] if len(members) == 1 else "{%s}x%d" % ("+".join(sorted(members)), a.json_depth)
        if tr_path:
            label += "(transport: %s)" % " > ".join(tr_path)
        memo[key] = (own + best, [label] + best_path)
        return memo[key]

    sys.setrecursionlimit(10000)
    for fn, b in sorted(frames.items(), key=lambda kv: -kv[1]):
        if b > a.max_frame:
            print("stack_check: FAIL frame %s = %d bytes > %d" % (fn, b, a.max_frame))
            ok = False
    print("largest frames: " + ", ".join("%s %d" % kv for kv in sorted(frames.items(), key=lambda kv: -kv[1])[:6]))
    for e in ENTRY_POINTS:
        if e not in comp:
            print("stack_check: FAIL entry point %s not found" % e)
            ok = False
            continue
        core, _ = cost(comp[e], core_frame)
        total, path = cost(comp[e], frame)
        status = "ok" if core <= a.max_core else "FAIL"
        if core > a.max_core:
            ok = False
        print("%-30s core %6d B   with platform budgets %6d B   %s   worst path: %s" %
              (e, core, total, status, " > ".join(path)))
    print("stack_check: %s" % ("ok" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
