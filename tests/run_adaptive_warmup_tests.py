"""Compile production CLI parsing/configuration and warmup exit predicates offline.

Usage: python tests/run_adaptive_warmup_tests.py --cc cc
Windows: --cc PATH/TO/zig.exe. No TLS, SSH or network transfers are required.
Function bodies are extracted unchanged, following run_adaptive_arrival_tests.py.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(text, name):
    match = re.search(r"(?m)^" + re.escape(name) + r"\(", text)
    if not match:
        raise ValueError("function not found: " + name)
    start = text.rfind("\n", 0, match.start() - 1) + 1
    end = text.index("\n}", match.start()) + 2
    return text[start:end]


def cli_test(role):
    text = (ROOT / f"demo/netins_udp_mini_api_{role}.c").read_text(encoding="utf-8")
    structure = re.search(r"typedef struct " + role + r"_options_s \{.*?\} "
                          + role + r"_options_t;", text, re.S).group()
    names = ["usage", "parse_u32", "parse_scheduler", "need_value", "parse_args",
             "api_logger", "copy_option_string", "configure_" + role]
    if role == "client":
        names.insert(3, "parse_cc")
    source = """
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xquic/netins_udp.h>
#include "demo/netins_udp_cli.h"
static uint64_t forwarded;
static int fail_warmup;
int netins_udp_set_opt(netins_udp_t *handle, int option, const void *value, size_t length)
{
    (void)handle;
    if (option == NETINS_UDP_OPT_ADAPTIVE_WARMUP_US) {
        assert(length == sizeof(uint64_t));
        memcpy(&forwarded, value, length);
        return fail_warmup ? -1 : 0;
    }
    return 0;
}
""" + structure + "\n" + "\n".join(function(text, name) for name in names)
    if role == "server":
        quota = (ROOT / "src/transport/scheduler/xqc_scheduler_quota.c").read_text(encoding="utf-8")
        source = ("#include <stdint.h>\nuint32_t xqc_quota_configured_us(void);\n" + source
                  + "\n#define XQC_QUOTA_DEFAULT_QUEUE_US 10000\n" + function(quota, "xqc_quota_configured_us"))
    base = ['"app", "--root", "/tmp"'] if role == "server" else [
        '"app", "--post", "--local", "input", "--remote", "/upload/input", "--scheduler", "adaptive"']
    args = ", ".join(base)
    source += f"""
int main(void)
{{
    (void)usage;
    uint64_t boundary;
    assert(netins_udp_parse_seconds_us("18446744073709.551615", &boundary) == 0 && boundary == UINT64_MAX);
    assert(netins_udp_parse_seconds_us("0.000001", &boundary) == 0 && boundary == 1);
    {role}_options_t options;
    char *defaults[] = {{{args}}};
    assert(parse_args(sizeof(defaults)/sizeof(defaults[0]), defaults, &options) == 0);
    assert(options.adaptive_warmup_us == 0);
    assert(configure_{role}(NULL, &options) == 0 && forwarded == 0);
    for (unsigned ms = 100; ms <= 1000; ms += 100) {{
        char seconds[16];
        snprintf(seconds, sizeof(seconds), "%u.%03u", ms/1000, ms%1000);
        char *fixed[] = {{{args}, "--adaptive-warmup-seconds", seconds}};
        assert(parse_args(sizeof(fixed)/sizeof(fixed[0]), fixed, &options) == 0);
        assert(options.adaptive_warmup_us == ms * UINT64_C(1000));
        assert(configure_{role}(NULL, &options) == 0 && forwarded == ms * UINT64_C(1000));
    }}
    char *invalid[] = {{"0", "-1", "nan", "inf", "1e3", "", "0.0000001", "1.2x", "1.",
                        "18446744073710", "18446744073709.551616"}};
    for (unsigned i=0; i<sizeof(invalid)/sizeof(invalid[0]); ++i) {{
        char *bad[] = {{{args}, "--adaptive-warmup-seconds", invalid[i]}};
        assert(parse_args(sizeof(bad)/sizeof(bad[0]), bad, &options) != 0);
    }}
    char *missing[] = {{{args}, "--adaptive-warmup-seconds"}};
    assert(parse_args(sizeof(missing)/sizeof(missing[0]), missing, &options) != 0);
    char *other[] = {{{args}, "--scheduler", "original_minrtt", "--adaptive-warmup-seconds", "0.1"}};
    assert(parse_args(sizeof(other)/sizeof(other[0]), other, &options) != 0);
    options.adaptive_warmup_us = 100000;
    fail_warmup = 1;
    assert(configure_{role}(NULL, &options) == -1);
"""
    if role == "server":
        source += """
    char *v2[] = {"app", "--root", "/tmp", "--scheduler", "adaptive-q2", "--adaptive-warmup-seconds", "2"};
    assert(parse_args(sizeof(v2)/sizeof(v2[0]), v2, &options) == 0);
    assert(options.adaptive_warmup_us == 2000000);
    char *quota[] = {"app", "--root", "/tmp", "--scheduler", "quota", "--adaptive-warmup-seconds", "0.9"};
    assert(parse_args((int)(sizeof(quota)/sizeof(*quota)), quota, &options) == 0);
    assert(options.scheduler == NETINS_UDP_SCHEDULER_QUOTA && options.adaptive_warmup_us == 900000);
"""
    else:
        source += """
    char *get[] = {"app", "--get", "--local", "output", "--remote", "/file", "--adaptive-warmup-seconds", "0.1"};
    assert(parse_args(sizeof(get)/sizeof(get[0]), get, &options) == 0);
    assert(options.scheduler == NETINS_UDP_SCHEDULER_ADAPTIVE && options.adaptive_warmup_us == 100000);
"""
    return source + f'    puts("PASS {role}: default, 10 duration values, invalid arguments, API forwarding/error");\n    return 0;\n}}\n'


def predicate_test():
    text = (ROOT / "src/transport/scheduler/xqc_scheduler_adaptive.c").read_text(encoding="utf-8")
    constants = "\n".join(line for line in text.splitlines() if line.startswith("#define XQC_ADAPTIVE_WARMUP_"))
    return """
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef int xqc_bool_t;
typedef uint64_t xqc_usec_t;
#define XQC_TRUE 1
#define XQC_FALSE 0
/* Boundary doubles for the fields read by the production predicate. */
typedef struct {uint64_t init_delivered;} path_state_t;
typedef struct {uint64_t warmup_sent, delivered_total; path_state_t *state;} xqc_adaptive_candidate_t;
typedef struct {uint64_t warmup_config_us;} xqc_adaptive_scheduler_t;
""" + constants + "\n" + function(text, "xqc_adaptive_delta_u64") + "\n" + function(text, "xqc_adaptive_warmup_complete") + """
int main(void)
{
    uint64_t us = 0;
    xqc_adaptive_scheduler_t a = {0};
    path_state_t state[2] = {{100}, {200}};
    xqc_adaptive_candidate_t paths[2] = {{0, 100, &state[0]}, {0, 200, &state[1]}};
    assert(!xqc_adaptive_warmup_complete(&a, paths, 2, 799999));
    assert(xqc_adaptive_warmup_complete(&a, paths, 2, 800000));
    for (unsigned i=0; i<2; ++i) {
        paths[i].warmup_sent = XQC_ADAPTIVE_WARMUP_BYTES_PER_PATH;
        paths[i].delivered_total += XQC_ADAPTIVE_WARMUP_DELIVERED_MIN;
    }
    assert(!xqc_adaptive_warmup_complete(&a, paths, 2, 499999));
    assert(xqc_adaptive_warmup_complete(&a, paths, 2, 500000));
    paths[1].delivered_total--;
    assert(!xqc_adaptive_warmup_complete(&a, paths, 2, 500000));
    for (us=100000; us<=1000000; us+=100000) {
        a.warmup_config_us = us;
        assert(!xqc_adaptive_warmup_complete(&a, paths, 2, us-1));
        assert(xqc_adaptive_warmup_complete(&a, paths, 2, us));
        assert(xqc_adaptive_warmup_complete(&a, paths, 2, us+12345));
    }
    a.warmup_config_us = 2000000;
    assert(!xqc_adaptive_warmup_complete(&a, paths, 2, 800000));
    assert(xqc_adaptive_warmup_complete(&a, paths, 2, 2000000));
    puts("PASS scheduler: legacy thresholds and fixed durations below/above old bounds");
    return 0;
}
"""


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    output = args.output or Path(tempfile.mkdtemp(prefix="xquic-warmup-tests-"))
    output.mkdir(parents=True, exist_ok=True)
    compiler = [args.cc] + (["cc"] if Path(args.cc).stem.lower() == "zig" else [])
    # MinGW is supported by XQUIC's socket shim convention, not POSIX headers.
    if os.name == "nt":
        for name in ("sys/socket.h", "arpa/inet.h"):
            shim = output / "compat" / name
            shim.parent.mkdir(parents=True, exist_ok=True)
            shim.write_text("#include <winsock2.h>\n#include <ws2tcpip.h>\n", encoding="utf-8")
    for kind, source in [(role, cli_test(role)) for role in ("server", "client")] + [("predicate", predicate_test())]:
        path = output / (kind + ".c")
        path.write_text(source, encoding="utf-8")
        binary = output / (kind + (".exe" if os.name == "nt" else ""))
        cmd = compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I.", "-Iinclude", str(path)]
        if os.name == "nt":
            cmd += ["-I" + str(output / "compat")]
        if kind != "predicate":
            cmd += ["src/transport/scheduler/adaptive_arrival_predictor.c"]
        if os.name != "nt":
            cmd += ["-lm"]
        result = subprocess.run(cmd + ["-o", str(binary)], cwd=ROOT, capture_output=True, text=True)
        if result.returncode:
            print(result.stdout + result.stderr)
            return result.returncode
        result = subprocess.run([str(binary)], cwd=ROOT, capture_output=True, text=True)
        print(result.stdout, end="")
        if result.returncode:
            print(result.stderr)
            return result.returncode
    print("Generated production slices and binaries:", output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
