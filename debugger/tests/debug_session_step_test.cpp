// Regression tests for stepping and breakpoint handling around
// JS_DEBUG_TRACE_RETURN events.
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "cdp/debug_session.h"

namespace {

struct Pause {
    std::string reason;
    std::string function;
    int line = -1; // 1-based
};

struct RunResult {
    std::vector<Pause> pauses;
    bool evaluated = false;
};

using PauseHook = std::function<void(DebugSession&, JSContext*, const json::Value&,
                                     size_t /*pause index*/)>;

RunResult run_script(const std::string& filename, const char* source,
                     int bp_line_0based, const PauseHook& hook) {
    RunResult result;

    JSRuntime* runtime = JS_NewRuntime();
    JSContext* context = JS_NewContext(runtime);
    if (!runtime || !context) {
        std::cerr << "failed to create JS runtime/context\n";
        std::exit(EXIT_FAILURE);
    }

    DebugSession session;
    session.set_enabled(true);
    session.add_script(filename, source);
    if (bp_line_0based >= 0)
        session.set_breakpoint_by_url(filename, bp_line_0based, 0);

    session.set_send_event([&](const std::string& method, const json::Value& params) {
        if (method != "Debugger.paused") return;

        Pause pause;
        pause.reason = params["reason"].get_string();
        const json::Value& frames = params["callFrames"];
        if (frames.is_array() && frames.size() > 0) {
            pause.function = frames[0]["functionName"].get_string();
            pause.line = frames[0]["location"]["lineNumber"].get_int() + 1;
        }
        result.pauses.push_back(pause);
        hook(session, context, params, result.pauses.size() - 1);
    });

    JS_SetDebugTraceHandler(context, DebugSession::debug_trace_handler, &session);

    JSValue value = JS_Eval(context, source, std::strlen(source), filename.c_str(),
                            JS_EVAL_TYPE_GLOBAL);
    result.evaluated = !JS_IsException(value);
    JS_FreeValue(context, value);
    JS_FreeContext(context);
    JS_FreeRuntime(runtime);
    return result;
}

bool check(bool cond, const std::string& what) {
    if (!cond) std::cerr << "FAILED: " << what << "\n";
    return cond;
}

// Stepping out of inner() must stop in the caller, on the statement that
// follows the call - not run to the end of the program.
static const char* kStepSource =
    "function inner(n) {\n"   // 1
    "    return n + 1;\n"     // 2
    "}\n"                     // 3
    "function caller() {\n"   // 4
    "    var x = inner(1);\n" // 5
    "    var y = x + 1;\n"    // 6
    "    return y;\n"          // 7
    "}\n"                     // 8
    "caller();\n";            // 9

bool test_step_out_lands_in_caller() {
    RunResult r = run_script("step-out.js", kStepSource, 1,
                             [](DebugSession& s, JSContext*, const json::Value&, size_t index) {
        if (index == 0) s.step_out();
        else s.resume();
    });

    if (!check(r.evaluated, "step-out script evaluated")) return false;
    if (!check(r.pauses.size() == 2, "step-out produced exactly two pauses")) return false;
    if (!check(r.pauses[0].function == "inner" && r.pauses[0].line == 2,
               "first pause is inner() at line 2"))
        return false;
    if (!check(r.pauses[1].reason == "step", "second pause is a step pause")) return false;
    return check(r.pauses[1].function == "caller" && r.pauses[1].line == 6,
                 "step out lands in caller() at line 6");
}

// Evaluating an expression while paused (what CDP Debugger.evaluateOnCallFrame
// does) must not shift the frame depth that step out starts from.
bool test_eval_while_paused_does_not_break_step_out() {
    RunResult r = run_script("step-out-eval.js", kStepSource, 1,
                             [](DebugSession& s, JSContext* ctx, const json::Value&,
                                size_t index) {
        if (index == 0) {
            JS_FreeValue(ctx, JS_Eval(ctx, "1 + 1", 5, "<debugger-eval>",
                                      JS_EVAL_TYPE_GLOBAL));
            s.step_out();
        } else {
            s.resume();
        }
    });

    if (!check(r.evaluated, "eval-while-paused script evaluated")) return false;
    if (!check(r.pauses.size() == 2, "eval-while-paused produced exactly two pauses"))
        return false;
    return check(r.pauses[1].reason == "step" && r.pauses[1].function == "caller" &&
                     r.pauses[1].line == 6,
                 "step out after an eval still lands in caller() at line 6");
}

// A breakpoint on a `return` line must fire once: the statement event and
// the JS_DEBUG_TRACE_RETURN event report the same line.
bool test_breakpoint_on_return_line_fires_once() {
    static const char* source =
        "function f() {\n"  // 1
        "    var c = 1;\n"  // 2
        "    return c;\n"   // 3
        "}\n"               // 4
        "f();\n";           // 5

    RunResult r = run_script("bp-return.js", source, 2,
                             [](DebugSession& s, JSContext*, const json::Value&, size_t) {
        s.resume();
    });

    if (!check(r.evaluated, "breakpoint script evaluated")) return false;
    if (!check(r.pauses.size() == 1, "return-line breakpoint fires once")) return false;
    return check(r.pauses[0].reason == "breakpoint" && r.pauses[0].line == 3,
                 "breakpoint pause is at line 3");
}

// Stepping over the statement before a `return` must not pause twice on the
// return line (the return event belongs to the frame being stepped in).
bool test_step_over_does_not_stop_on_own_return() {
    static const char* source =
        "function g() {\n"  // 1
        "    var c = 1;\n"  // 2
        "    return c;\n"   // 3
        "}\n"               // 4
        "g();\n";           // 5

    RunResult r = run_script("step-over.js", source, 1,
                             [](DebugSession& s, JSContext*, const json::Value&, size_t index) {
        if (index == 0) s.step_over();
        else s.resume();
    });

    if (!check(r.evaluated, "step-over script evaluated")) return false;
    if (!check(r.pauses.size() == 2, "step-over produced exactly two pauses")) return false;
    if (!check(r.pauses[1].reason == "step" && r.pauses[1].line == 3,
               "step over lands on the return statement"))
        return false;
    return true;
}

} // namespace

int main() {
    bool ok = true;
    ok = test_step_out_lands_in_caller() && ok;
    ok = test_eval_while_paused_does_not_break_step_out() && ok;
    ok = test_breakpoint_on_return_line_fires_once() && ok;
    ok = test_step_over_does_not_stop_on_own_return() && ok;
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
