#!/bin/bash
#
# Validate broker-dependent integration test executables
#
# Builds the POSIX test tree and runs the broker integration tests with
# their documented harnesses:
#
#   * mqtt_functional_tests         local TLS broker on 127.0.0.1:8883
#                                   (certificates generated into the gitignored
#                                   `cert/` dir by scripts/generate_mqtt_test_certs.sh)
#   * mqtt_will_broker_tests        plaintext Mosquitto on 127.0.0.1:1887;
#                                   asserts the broker last will: a clean
#                                   mqtt_app_deinit() does not publish it,
#                                   an unclean client termination does
#   * hq_homeassistant_will_broker_tests
#                                   plaintext Mosquitto on 127.0.0.1:1888;
#                                   asserts the Home Assistant availability
#                                   will: an uncleanly killed adapter session
#                                   makes the broker report `offline` on the
#                                   availability topic (retained), while a
#                                   clean hq_integration_deinit() publishes
#                                   `offline` itself
#   * hq_homeassistant_broker_tests
#                                   plaintext Mosquitto on 127.0.0.1:1889;
#                                   asserts the dimmable light of the platform
#                                   entity set end to end: the discovery
#                                   documents of all entities, the on/off and
#                                   brightness command flow with the answers on
#                                   .../cmd/<name>/res, and the rejection of an
#                                   out-of-bounds brightness
#   * hq_homeassistant_mtls_broker_tests
#                                   mutual-TLS Mosquitto on 127.0.0.1:8890
#                                   plus a hostname-mismatch endpoint on
#                                   127.0.0.1:8891: the adapter
#                                   connects with mTLS through the verified
#                                   transport, the discovery/
#                                   state/availability publications are
#                                   asserted on the wire, the availability
#                                   will is observed on an unclean
#                                   kill, and the negative cases (unknown
#                                   client CA, hostname mismatch, plaintext
#                                   against the TLS port) prove verification
#                                   is never bypassed; certificates from
#                                   scripts/generate_mqtt_test_certs.sh plus
#                                   the harness-generated negative material
#                                   under the gitignored build/ha_mtls_certs/
#   * hq_nodered_broker_tests       plaintext Mosquitto on 127.0.0.1:1890;
#                                   asserts the hq/v1 session of the Node-RED
#                                   bridge on the wire: `meta` (retained),
#                                   `availability` = `online` (retained) and the
#                                   `state_payload` envelope (retained) in that
#                                   order, their replay to a new subscriber, and
#                                   the availability of the session at both ends
#                                   (broker last will on an unclean kill,
#                                   `offline` published by
#                                   hq_integration_deinit() on a clean shutdown),
#                                   child commands and removal, and the
#                                   re-announcement of children after a reconnect
#   * hq_nodered_broker_tests --acl plaintext Mosquitto on 127.0.0.1:1892 with
#                                   the ACL tests/hq_nodered/nodered_acl.json
#                                   (gateway and child prefixes only): child
#                                   commands arrive, a child outside the ACL
#                                   is reported as a refused subscription
#   * escape_room_broker_test        plaintext Mosquitto on 127.0.0.1:1891 and
#                                   a preconfigured SocketCAN interface; runs the
#                                   Node-RED gateway and two POSIX CAN nodes and
#                                   checks live and retained meta, availability
#                                   and state for the gateway and both children
#   * tb_reconnect_integration_tests  local Mosquitto on 127.0.0.1:1884 plus
#                                   broker stop/start commands via env vars
#   * tb_tls_integration_tests      trusted, unknown-CA and hostname-mismatch
#                                   TLS endpoints on localhost:8885 / 8886
#                                   (certificates in cert/tls_it/, which is
#                                    generated and gitignored)
#
# For each binary whose environment is available it asserts:
#   * the process exits 0,
#   * Unity reports the expected number of tests and zero failures,
#   * Unity's verdict is OK,
#   * Unity identifies the reported test cases by name (PASS/FAIL lines),
#   * no manual/custom result-tracking summary remains in the output.
#
# It also asserts that setup failures surface through the Unity FAIL API rather
# than a hidden "ALL TESTS PASSED" counter: a deliberately incomplete run must
# produce Unity FAIL lines naming each aborted case and a non-zero exit code.
#
# Infrastructure that cannot be acquired (for example no Docker daemon, or a
# broker image that is not available) is reported as NOT RUN and is *never*
# counted as a passing test.
#
# No source file is modified: this script only reads the build tree, drives the
# gitignored certificate directory under cert/tls_it and the broker container
# lifecycle, and captures the test output.
#

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

# Build directory (defaults to the task-mandated `build` tree). Resolved to an
# absolute path so host paths handed to Docker bind mounts are always absolute
# (Docker rejects relative host paths for -v volumes).
BUILD_DIR="${1:-$PROJECT_DIR/build}"
case "$BUILD_DIR" in
    /*) : ;;
    *) BUILD_DIR="$PWD/$BUILD_DIR" ;;
esac
TESTS_DIR="$BUILD_DIR/tests"

# Docker image used for the local Mosquitto brokers.
BROKER_IMAGE="${TASK529_BROKER_IMAGE:-eclipse-mosquitto:2}"

pass=0
fail=0
skipped=0

note()  { printf '\n==> %s\n' "$*"; }
ok()    { printf '    PASS: %s\n' "$*"; pass=$((pass + 1)); }
bad()   { printf '    FAIL: %s\n' "$*" >&2; fail=$((fail + 1)); }
skip()  { printf '    NOT RUN: %s\n' "$*"; skipped=$((skipped + 1)); }

CUSTOM_SUMMARY_RE='Total failed tests|tests_passed|Total tests|Success rate|Failed:|Passed:|ALL TESTS PASSED|tests failed|tests passed'

# -----------------------------------------------------------------------------
# Validate a captured run against the expected Unity test count.
# -----------------------------------------------------------------------------
validate_unity_result() {
    local name="$1"; shift
    local exe="$1"; shift
    local rc="$1"; shift
    local log="$1"; shift
    local expected="$1"
    local summary reported verdict total_pass unique_pass failed_pass error

    # 1. The process must exit 0.
    if [ "$rc" -eq 0 ]; then
        ok "process exited with code 0"
    else
        bad "process exited with code $rc (expected 0)"
        error=yes
    fi

    # 2. Unity summary present, expected count, zero failures.
    summary="$(grep -E '^[0-9]+ Tests [0-9]+ Failures [0-9]+ Ignored[[:space:]]*$' "$log" | tail -n 1)"
    if [ -z "$summary" ]; then
        bad "no Unity summary line found"
    else
        reported="$(printf '%s\n' "$summary" | awk '{print $1}')"
        if [ "$reported" = "$expected" ]; then
            ok "Unity summary reports $reported tests (expected $expected)"
        else
            bad "Unity summary reports $reported tests (expected $expected)"
            error=yes
        fi
        if printf '%s\n' "$summary" | grep -qE '^[0-9]+ Tests 0 Failures 0 Ignored[[:space:]]*$'; then
            ok "zero failures reported"
        else
            bad "failures present in summary: $summary"
            error=yes
        fi
    fi

    # 3. Unity verdict must be OK.
    verdict="$(grep -E '^(OK|FAIL)$' "$log" | tail -n 1)"
    if [ "$verdict" = "OK" ]; then
        ok "Unity verdict: OK"
    else
        bad "Unity verdict is not OK: '${verdict}'"
        error=yes
    fi

    # 4. No manual/custom result-tracking summary may remain.
    if grep -qiE "$CUSTOM_SUMMARY_RE" "$log"; then
        bad "manual/custom result-tracking summary found"
        error=yes
    else
        ok "no manual/custom result-tracking summary present"
    fi

    # 5. All expected test cases reported by name and none duplicated/failed.
    failed_pass="$(grep -cE ':[A-Za-z0-9_]+:FAIL$' "$log")"
    total_pass="$(grep -cE ':[A-Za-z0-9_]+:PASS$' "$log")"
    unique_pass="$(grep -oE '[A-Za-z0-9_]+:PASS$' "$log" | sort -u | wc -l)"
    if [ "$total_pass" -eq "$expected" ] && [ "$unique_pass" -eq "$expected" ]; then
        ok "reported $total_pass unique PASS lines (expected $expected)"
    else
        bad "expected $expected unique PASS lines, got total=$total_pass unique=$unique_pass"
        error=yes
    fi
    if [ "$failed_pass" -eq 0 ]; then
        ok "no per-test FAIL lines"
    else
        bad "$failed_pass per-test FAIL lines present"
        error=yes
    fi
}

# -----------------------------------------------------------------------------
# Pre-flight: configure and build the task-mandated tree.
# -----------------------------------------------------------------------------
note "Configuring POSIX test build in $BUILD_DIR"
cmake -B "$BUILD_DIR" \
  -DHQ_DEFCONFIG="$PROJECT_DIR/defconfig/posix.defconfig" \
  -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON \
  > "$BUILD_DIR/cfg_529.log" 2>&1
cmake --build "$BUILD_DIR" > "$BUILD_DIR/build_529.log" 2>&1

FUNC_BIN="$TESTS_DIR/mqtt_functional_tests"
WILL_BIN="$TESTS_DIR/mqtt_will_broker_tests"
HA_WILL_BIN="$TESTS_DIR/hq_homeassistant_will_broker_tests"
HA_BROKER_BIN="$TESTS_DIR/hq_homeassistant_broker_tests"
NR_BROKER_BIN="$TESTS_DIR/hq_nodered_broker_tests"
RECON_BIN="$TESTS_DIR/tb_reconnect_integration_tests"
TLS_BIN="$TESTS_DIR/tb_tls_integration_tests"

if [ ! -x "$FUNC_BIN" ] || [ ! -x "$WILL_BIN" ] || [ ! -x "$RECON_BIN" ] || [ ! -x "$TLS_BIN" ]; then
    bad "build did not produce all four integration executables"
    printf '\n== VALIDATION SUMMARY: %d passed, %d failed, %d skipped ==\n' \
        "$pass" "$fail" "$skipped"
    exit 1
fi
ok "build produced all four integration executables"

# -----------------------------------------------------------------------------
# Infrastructure availability flags.
# -----------------------------------------------------------------------------
docker_ok=1
if ! command -v docker >/dev/null 2>&1 || ! docker ps >/dev/null 2>&1; then
    docker_ok=0
fi
openssl_ok=1
if ! command -v openssl >/dev/null 2>&1; then
    openssl_ok=0
fi

# The test-only TLS material is never committed: generate it into the
# gitignored cert/ directory (a complete existing set is kept).
if [ "$openssl_ok" -eq 1 ]; then
    bash "$PROJECT_DIR/scripts/generate_mqtt_test_certs.sh" >/dev/null 2>&1 || \
        note "certificate generation failed; TLS cases will be skipped"
    # The keys are test-only; the broker containers run as another uid and
    # must be able to read the bind-mounted files.
    chmod 644 "$PROJECT_DIR"/cert/*.key 2>/dev/null || true
fi

# -----------------------------------------------------------------------------
# 1) mqtt_functional_tests — TLS broker on 127.0.0.1:8883.
# -----------------------------------------------------------------------------
note "mqtt_functional_tests — TLS broker on 127.0.0.1:8883"
FUNC_BROKER="hq_t529_mqtt_func"
if [ ! -x "$FUNC_BIN" ]; then
    skip "executable missing: $FUNC_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; TLS broker on 8883 not started"
elif [ ! -f "$PROJECT_DIR/cert/server.crt" ] || [ ! -f "$PROJECT_DIR/cert/server.key" ]; then
    skip "certificates under cert/ missing and could not be generated (openssl needed; required to serve TLS on 8883)"
else
    WORKDIR="$BUILD_DIR/t529_func"
    mkdir -p "$WORKDIR"
    cat > "$WORKDIR/mosquitto.conf" <<EOF
listener 8883 0.0.0.0
allow_anonymous true
cafile /mosq/certs/ca.crt
certfile /mosq/certs/server.crt
keyfile /mosq/certs/server.key
require_certificate false
EOF
    docker rm -f "$FUNC_BROKER" >/dev/null 2>&1
    if ! docker run -d --name "$FUNC_BROKER" \
        -p 8883:8883 \
        -v "$PROJECT_DIR/cert:/mosq/certs:ro" \
        -v "$WORKDIR/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro" \
        "$BROKER_IMAGE" >/dev/null 2>&1; then
        skip "TLS broker container failed to start; mqtt_functional_tests not run"
    else
        sleep 2
        if ! docker ps --format '{{.Names}}' | grep -qx "$FUNC_BROKER"; then
            skip "TLS broker did not stay up; mqtt_functional_tests not run"
        else
            log="$BUILD_DIR/mqtt.functional.log"
            (cd "$PROJECT_DIR" && timeout 120 "$FUNC_BIN") > "$log" 2>&1
            rc=$?
            validate_unity_result "mqtt_functional_tests" "$FUNC_BIN" "$rc" "$log" 10
        fi
        docker rm -f "$FUNC_BROKER" >/dev/null 2>&1
    fi
fi

# -----------------------------------------------------------------------------
# 1b) mqtt_will_broker_tests — broker last will on a plaintext broker.
#
# The will is a broker-session property, so the assertion is the real one: a
# clean mqtt_app_deinit() (MQTT DISCONNECT) must not publish the will, an
# unclean client termination must.  A plaintext listener keeps the suite
# independent of the generated certificate set; the mTLS case is a separate suite.
# The binary exits 77 when no broker answers, which is reported as NOT RUN and
# never counted as a pass.
# -----------------------------------------------------------------------------
note "mqtt_will_broker_tests — broker last will on 127.0.0.1:1887"
WILL_BROKER="hq_t529_mqtt_will"
if [ ! -x "$WILL_BIN" ]; then
    skip "executable missing: $WILL_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; plaintext broker on 1887 not started"
else
    WWORKDIR="$BUILD_DIR/t529_will"
    mkdir -p "$WWORKDIR"
    cat > "$WWORKDIR/mosquitto.conf" <<EOF
listener 1887 0.0.0.0
allow_anonymous true
EOF
    docker rm -f "$WILL_BROKER" >/dev/null 2>&1
    if ! docker run -d --name "$WILL_BROKER" \
        -p 1887:1887 \
        -v "$WWORKDIR/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro" \
        "$BROKER_IMAGE" >/dev/null 2>&1; then
        skip "broker container failed to start; mqtt_will_broker_tests not run"
    else
        sleep 2
        if ! docker ps --format '{{.Names}}' | grep -qx "$WILL_BROKER"; then
            skip "broker did not stay up; mqtt_will_broker_tests not run"
        else
            wlog="$BUILD_DIR/mqtt.will.log"
            (cd "$PROJECT_DIR" && HQ_WILL_BROKER_URL="mqtt://127.0.0.1:1887" \
                timeout 120 "$WILL_BIN") > "$wlog" 2>&1
            wrc=$?
            if [ "$wrc" -eq 77 ]; then
                skip "mqtt_will_broker_tests found no broker (exit 77); not run"
            else
                validate_unity_result "mqtt_will_broker_tests" "$WILL_BIN" \
                    "$wrc" "$wlog" 2
            fi
        fi
        docker rm -f "$WILL_BROKER" >/dev/null 2>&1
    fi
fi

# -----------------------------------------------------------------------------
# 1c) hq_homeassistant_will_broker_tests — Home Assistant availability will.
#
# The same broker-session property, asserted one layer up: the adapter registers
# the will for the availability topic of the device, so killing its session
# uncleanly must make the broker publish `offline` there, while a clean
# hq_integration_deinit() publishes `offline` itself (a DISCONNECT suppresses the
# will).  Its own plaintext listener keeps the suite independent of the
# generated certificate set; the mTLS case is a separate suite.  The binary exits 77 when
# no broker answers, which is reported as NOT RUN and never counted as a pass.
# -----------------------------------------------------------------------------
note "hq_homeassistant_will_broker_tests — availability will on 127.0.0.1:1888"
HA_WILL_BROKER="hq_t530_ha_will"
if [ ! -x "$HA_WILL_BIN" ]; then
    skip "executable missing: $HA_WILL_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; plaintext broker on 1888 not started"
else
    HAW_WORKDIR="$BUILD_DIR/t530_ha_will"
    mkdir -p "$HAW_WORKDIR"
    cat > "$HAW_WORKDIR/mosquitto.conf" <<EOF
listener 1888 0.0.0.0
allow_anonymous true
EOF
    docker rm -f "$HA_WILL_BROKER" >/dev/null 2>&1
    if ! docker run -d --name "$HA_WILL_BROKER" \
        -p 1888:1888 \
        -v "$HAW_WORKDIR/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro" \
        "$BROKER_IMAGE" >/dev/null 2>&1; then
        skip "broker container failed to start; hq_homeassistant_will_broker_tests not run"
    else
        sleep 2
        if ! docker ps --format '{{.Names}}' | grep -qx "$HA_WILL_BROKER"; then
            skip "broker did not stay up; hq_homeassistant_will_broker_tests not run"
        else
            hawlog="$BUILD_DIR/ha.will.log"
            (cd "$PROJECT_DIR" && HQ_HA_WILL_BROKER_URL="mqtt://127.0.0.1:1888" \
                timeout 180 "$HA_WILL_BIN") > "$hawlog" 2>&1
            hawrc=$?
            if [ "$hawrc" -eq 77 ]; then
                skip "hq_homeassistant_will_broker_tests found no broker (exit 77); not run"
            else
                validate_unity_result "hq_homeassistant_will_broker_tests" \
                    "$HA_WILL_BIN" "$hawrc" "$hawlog" 2
            fi
        fi
        docker rm -f "$HA_WILL_BROKER" >/dev/null 2>&1
    fi
fi

# -----------------------------------------------------------------------------
# 1d) hq_homeassistant_broker_tests — the dimmable light of the entity set.
#
# The light entity end to end on the wire: the discovery documents of all three
# entities, the on/off and brightness commands of the light with their answers
# on .../cmd/<name>/res, and the rejection of an out-of-bounds brightness.  Its
# own plaintext listener keeps the suite independent of the generated
# certificate set; the mTLS case is a separate suite.  The binary exits 77 when no
# broker answers, which is reported as NOT RUN and never counted as a pass.
# -----------------------------------------------------------------------------
note "hq_homeassistant_broker_tests — dimmable light on 127.0.0.1:1889"
HA_BROKER="hq_t532_ha_light"
if [ ! -x "$HA_BROKER_BIN" ]; then
    skip "executable missing: $HA_BROKER_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; plaintext broker on 1889 not started"
else
    HAB_WORKDIR="$BUILD_DIR/t532_ha_light"
    mkdir -p "$HAB_WORKDIR"
    cat > "$HAB_WORKDIR/mosquitto.conf" <<EOF
listener 1889 0.0.0.0
allow_anonymous true
EOF
    docker rm -f "$HA_BROKER" >/dev/null 2>&1
    # Keep Docker's own diagnosis: the usual cause is a foreign listener on 1889
    # (a container left behind by an aborted run, or a local broker), and a bare
    # "failed to start" would hide that. Docker's last line is only the
    # "see --help" hint, so the error line is picked out by its prefix.
    if ! docker run -d --name "$HA_BROKER" \
        -p 1889:1889 \
        -v "$HAB_WORKDIR/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro" \
        "$BROKER_IMAGE" > "$BUILD_DIR/t532_ha_light.run.log" 2>&1; then
        habwhy=$(grep -m1 -E '^docker: Error|Bind for' \
            "$BUILD_DIR/t532_ha_light.run.log" 2>/dev/null)
        skip "broker container failed to start, port 1889 taken? ${habwhy:-see $BUILD_DIR/t532_ha_light.run.log}"
    else
        sleep 2
        if ! docker ps --format '{{.Names}}' | grep -qx "$HA_BROKER"; then
            skip "broker did not stay up; hq_homeassistant_broker_tests not run"
        else
            hablog="$BUILD_DIR/ha.light.log"
            (cd "$PROJECT_DIR" && HQ_HA_LIGHT_BROKER_URL="mqtt://127.0.0.1:1889" \
                timeout 180 "$HA_BROKER_BIN") > "$hablog" 2>&1
            habrc=$?
            if [ "$habrc" -eq 77 ]; then
                skip "hq_homeassistant_broker_tests found no broker (exit 77); not run"
            else
                validate_unity_result "hq_homeassistant_broker_tests" \
                    "$HA_BROKER_BIN" "$habrc" "$hablog" 3
            fi
        fi
        docker rm -f "$HA_BROKER" >/dev/null 2>&1
    fi
fi

# -----------------------------------------------------------------------------
# 1e) hq_homeassistant_mtls_broker_tests — the HA adapter over mutual TLS
#
#
# Two Mosquitto containers whose TLS listeners demand a client certificate
# (require_certificate true, the CA of the generated certificate set):
#
#   * 127.0.0.1:8890 — the trusted endpoint.  It serves the server certificate
#     generated by `bash scripts/generate_mqtt_test_certs.sh`
#     (cert/server.crt, SAN DNS:localhost,IP:127.0.0.1) and demands the
#     generated client identity (cert/client.crt).  The adapter connects to it
#     through the verified-transport path (mqtts:// + CA + client cert/key), and the
#     suite asserts the discovery/state/availability publications on the wire
#     and the availability will on an unclean kill of the device process.
#   * 127.0.0.1:8891 — the hostname-mismatch endpoint: a certificate issued
#     for another name (wronghost.local) by a second CA, for the negative
#     case that a verified client rejects the handshake.
#
# The negative client material (a second CA and a client identity it signed)
# is generated by the harness into the gitignored build/ha_mtls_certs/
# directory; no certificate or key is committed and nothing is printed.  The
# binary exits 77 when no broker or no certificates are available, which is
# reported as NOT RUN and never counted as a pass.
# -----------------------------------------------------------------------------
note "hq_homeassistant_mtls_broker_tests — mTLS brokers on 127.0.0.1:8890 / 8891"
HA_MTLS_BIN="$TESTS_DIR/hq_homeassistant_mtls_broker_tests"
HA_MTLS_OK="hq_t534_ha_mtls"
HA_MTLS_BADHOST="hq_t534_ha_mtls_badhost"
HA_MTLS_OK_PORT=8890
HA_MTLS_BADHOST_PORT=8891
if [ ! -x "$HA_MTLS_BIN" ]; then
    skip "executable missing: $HA_MTLS_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; mTLS brokers on 8890/8891 not started"
elif [ "$openssl_ok" -ne 1 ]; then
    skip "openssl unavailable; the mTLS negative material cannot be generated"
elif [ ! -f "$PROJECT_DIR/cert/ca.crt" ] || [ ! -f "$PROJECT_DIR/cert/server.crt" ] || \
     [ ! -f "$PROJECT_DIR/cert/server.key" ] || [ ! -f "$PROJECT_DIR/cert/client.crt" ] || \
     [ ! -f "$PROJECT_DIR/cert/client.key" ]; then
    skip "certificates of scripts/generate_mqtt_test_certs.sh missing (cert/{ca,server,client}.{crt,key}) - the mTLS case cannot run"
else
    # The gitignored working directory of this case: generated material never
    # enters the tree.  It lives under the build directory (not cert/tls_it/,
    # whose flat contents the ThingsBoard TLS harness owns and cleans).
    HAM_DIR="$BUILD_DIR/ha_mtls_certs"
    mkdir -p "$HAM_DIR"

    # A second CA and a client identity it signed: the broker of the trusted
    # endpoint refuses it (it demands an identity signed by its own CA).
    if [ ! -f "$HAM_DIR/client_untrusted.crt" ]; then
        openssl genrsa -out "$HAM_DIR/ca_wrong.key" 2048 >/dev/null 2>&1 && \
        openssl req -x509 -new -nodes -key "$HAM_DIR/ca_wrong.key" -sha256 -days 825 \
            -subj "/C=PL/ST=Mazowieckie/L=Warsaw/O=HQ Platform/OU=QA/CN=hq-mtls-wrong-ca" \
            -out "$HAM_DIR/ca_wrong.crt" >/dev/null 2>&1 && \
        openssl genrsa -out "$HAM_DIR/client_untrusted.key" 2048 >/dev/null 2>&1 && \
        openssl req -new -key "$HAM_DIR/client_untrusted.key" \
            -subj "/C=PL/ST=Mazowieckie/L=Warsaw/O=HQ Platform/OU=QA/CN=hq-mtls-untrusted-client" \
            -out "$HAM_DIR/client_untrusted.csr" >/dev/null 2>&1 && \
        printf 'extendedKeyUsage=clientAuth\nkeyUsage=digitalSignature,keyEncipherment\n' \
            > "$HAM_DIR/client_untrusted.ext" && \
        openssl x509 -req -in "$HAM_DIR/client_untrusted.csr" \
            -CA "$HAM_DIR/ca_wrong.crt" -CAkey "$HAM_DIR/ca_wrong.key" -CAcreateserial \
            -out "$HAM_DIR/client_untrusted.crt" -days 825 -sha256 \
            -extfile "$HAM_DIR/client_untrusted.ext" >/dev/null 2>&1 || \
            { rm -rf "$HAM_DIR"; skip "mTLS negative material generation failed"; }
    fi

    # The hostname-mismatch server certificate: issued by the second CA for
    # wronghost.local, so a client that verifies hostnames (and trusts either
    # CA of this harness) rejects the handshake.
    if [ ! -f "$HAM_DIR/server_badhost.crt" ]; then
        openssl genrsa -out "$HAM_DIR/server_badhost.key" 2048 >/dev/null 2>&1 && \
        openssl req -new -key "$HAM_DIR/server_badhost.key" \
            -subj "/C=PL/ST=Mazowieckie/L=Warsaw/O=HQ Platform/OU=QA/CN=wronghost.local" \
            -out "$HAM_DIR/server_badhost.csr" >/dev/null 2>&1 && \
        printf 'subjectAltName=DNS:wronghost.local\nextendedKeyUsage=serverAuth\nkeyUsage=digitalSignature,keyEncipherment\n' \
            > "$HAM_DIR/server_badhost.ext" && \
        openssl x509 -req -in "$HAM_DIR/server_badhost.csr" \
            -CA "$HAM_DIR/ca_wrong.crt" -CAkey "$HAM_DIR/ca_wrong.key" -CAcreateserial \
            -out "$HAM_DIR/server_badhost.crt" -days 825 -sha256 \
            -extfile "$HAM_DIR/server_badhost.ext" >/dev/null 2>&1 || \
            { rm -rf "$HAM_DIR"; skip "mTLS mismatch material generation failed"; }
    fi

    # Bind mounts need the container user to read the keys (0600 host files
    # cannot be read by the mosquitto uid).
    chmod 644 "$PROJECT_DIR/cert/server.key" "$PROJECT_DIR/cert/client.key" \
              "$HAM_DIR/server_badhost.key" 2>/dev/null

    HAM_WORKDIR="$BUILD_DIR/t534_ha_mtls"
    mkdir -p "$HAM_WORKDIR"
    # Trusted endpoint: the CA, the server and the client identity of the
    # generated set; the broker demands the client certificate (mTLS).
    cat > "$HAM_WORKDIR/mosquitto_ok.conf" <<EOF
listener ${HA_MTLS_OK_PORT} 0.0.0.0
allow_anonymous true
cafile /mosq/certs/ca.crt
certfile /mosq/certs/server.crt
keyfile /mosq/certs/server.key
require_certificate true
use_identity_as_username false
EOF
    # Hostname-mismatch endpoint: same client demand, certificate for
    # wronghost.local signed by the second CA.
    cat > "$HAM_WORKDIR/mosquitto_badhost.conf" <<EOF
listener ${HA_MTLS_BADHOST_PORT} 0.0.0.0
allow_anonymous true
cafile /mosq/certs/ca_wrong.crt
certfile /mosq/certs/server_badhost.crt
keyfile /mosq/certs/server_badhost.key
require_certificate true
use_identity_as_username false
EOF

    docker rm -f "$HA_MTLS_OK" "$HA_MTLS_BADHOST" >/dev/null 2>&1
    if ! docker run -d --name "$HA_MTLS_OK" \
        -p "${HA_MTLS_OK_PORT}:${HA_MTLS_OK_PORT}" \
        -v "$PROJECT_DIR/cert:/mosq/certs:ro" \
        -v "$HAM_WORKDIR/mosquitto_ok.conf:/mosquitto/config/mosquitto.conf:ro" \
        "$BROKER_IMAGE" > "$HAM_WORKDIR/ok.run.log" 2>&1; then
        hamwhy=$(grep -m1 -E '^docker: Error|Bind for' "$HAM_WORKDIR/ok.run.log" 2>/dev/null)
        skip "mTLS broker container failed to start, port ${HA_MTLS_OK_PORT} taken? ${hamwhy:-see $HAM_WORKDIR/ok.run.log}"
    elif ! docker run -d --name "$HA_MTLS_BADHOST" \
        -p "${HA_MTLS_BADHOST_PORT}:${HA_MTLS_BADHOST_PORT}" \
        -v "$HAM_DIR:/mosq/certs:ro" \
        -v "$HAM_WORKDIR/mosquitto_badhost.conf:/mosquitto/config/mosquitto.conf:ro" \
        "$BROKER_IMAGE" > "$HAM_WORKDIR/badhost.run.log" 2>&1; then
        hamwhy=$(grep -m1 -E '^docker: Error|Bind for' "$HAM_WORKDIR/badhost.run.log" 2>/dev/null)
        docker rm -f "$HA_MTLS_OK" >/dev/null 2>&1
        skip "mismatch broker container failed to start, port ${HA_MTLS_BADHOST_PORT} taken? ${hamwhy:-see $HAM_WORKDIR/badhost.run.log}"
    else
        sleep 2
        if ! docker ps --format '{{.Names}}' | grep -qx "$HA_MTLS_OK"; then
            docker rm -f "$HA_MTLS_BADHOST" >/dev/null 2>&1
            skip "mTLS broker did not stay up; hq_homeassistant_mtls_broker_tests not run"
        elif ! docker ps --format '{{.Names}}' | grep -qx "$HA_MTLS_BADHOST"; then
            docker rm -f "$HA_MTLS_OK" >/dev/null 2>&1
            skip "mismatch broker did not stay up; hq_homeassistant_mtls_broker_tests not run"
        else
            hamlog="$BUILD_DIR/ha.mtls.log"
            (cd "$PROJECT_DIR" && \
                HQ_HA_MTLS_BROKER_URL="mqtts://127.0.0.1:${HA_MTLS_OK_PORT}" \
                HQ_HA_MTLS_MISMATCH_URL="mqtts://127.0.0.1:${HA_MTLS_BADHOST_PORT}" \
                HQ_HA_MTLS_CA_PATH="$PROJECT_DIR/cert/ca.crt" \
                HQ_HA_MTLS_CLIENT_CERT_PATH="$PROJECT_DIR/cert/client.crt" \
                HQ_HA_MTLS_CLIENT_KEY_PATH="$PROJECT_DIR/cert/client.key" \
                HQ_HA_MTLS_UNKNOWN_CA_PATH="$HAM_DIR/ca_wrong.crt" \
                HQ_HA_MTLS_UNTRUSTED_CERT_PATH="$HAM_DIR/client_untrusted.crt" \
                HQ_HA_MTLS_UNTRUSTED_KEY_PATH="$HAM_DIR/client_untrusted.key" \
                timeout 300 "$HA_MTLS_BIN") > "$hamlog" 2>&1
            hamrc=$?
            if [ "$hamrc" -eq 77 ]; then
                skip "hq_homeassistant_mtls_broker_tests found no broker or no certificates (exit 77); not run"
            else
                validate_unity_result "hq_homeassistant_mtls_broker_tests" \
                    "$HA_MTLS_BIN" "$hamrc" "$hamlog" 5
            fi
        fi
        docker rm -f "$HA_MTLS_OK" "$HA_MTLS_BADHOST" >/dev/null 2>&1
    fi
fi

# -----------------------------------------------------------------------------
# 1f) hq_nodered_broker_tests — the hq/v1 session of the Node-RED bridge.
#
# The session of the bridge on the wire: `meta`, `availability` = `online` and
# the `state_payload` envelope are retained on the topics of the device, a new
# subscriber receives them again, an unclean kill is reported by the broker last
# will, and a clean hq_integration_deinit() publishes `offline` itself. Its own
# plaintext listener keeps the suite independent of the generated certificate
# set. The binary exits 77 when no broker answers, which is reported as NOT RUN
# and never counted as a pass.
# -----------------------------------------------------------------------------
note "hq_nodered_broker_tests — hq/v1 session on 127.0.0.1:1890"
NR_BROKER="hq_nodered_broker"
if [ ! -x "$NR_BROKER_BIN" ]; then
    skip "executable missing: $NR_BROKER_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; plaintext broker on 1890 not started"
else
    NRB_WORKDIR="$BUILD_DIR/nodered_broker"
    mkdir -p "$NRB_WORKDIR"
    cat > "$NRB_WORKDIR/mosquitto.conf" <<EOF
listener 1890 0.0.0.0
allow_anonymous true
EOF
    docker rm -f "$NR_BROKER" >/dev/null 2>&1
    if ! docker run -d --name "$NR_BROKER" \
        -p 1890:1890 \
        -v "$NRB_WORKDIR/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro" \
        "$BROKER_IMAGE" > "$NRB_WORKDIR/run.log" 2>&1; then
        nrbwhy=$(grep -m1 -E '^docker: Error|Bind for' \
            "$NRB_WORKDIR/run.log" 2>/dev/null)
        skip "broker container failed to start, port 1890 taken? ${nrbwhy:-see $NRB_WORKDIR/run.log}"
    else
        sleep 2
        if ! docker ps --format '{{.Names}}' | grep -qx "$NR_BROKER"; then
            skip "broker did not stay up; hq_nodered_broker_tests not run"
        else
            nrblog="$BUILD_DIR/nodered.broker.log"
            (cd "$PROJECT_DIR" && \
                HQ_NODERED_BROKER_URL="mqtt://127.0.0.1:1890" \
                timeout 180 "$NR_BROKER_BIN") > "$nrblog" 2>&1
            nrb_rc=$?
            if [ "$nrb_rc" -eq 77 ]; then
                skip "hq_nodered_broker_tests found no broker (exit 77); not run"
            else
                validate_unity_result "hq_nodered_broker_tests" \
                    "$NR_BROKER_BIN" "$nrb_rc" "$nrblog" 6
            fi
        fi
        docker rm -f "$NR_BROKER" >/dev/null 2>&1
    fi
fi

# The same binary against a broker that grants the prefixes of the gateway and
# its children only.  Mosquitto's acl_file never refuses a SUBSCRIBE, so the ACL
# is a dynamic-security one, which answers with the SUBACK failure code.
note "hq_nodered_broker_tests --acl — prefix ACL on 127.0.0.1:1892"
NR_ACL_BROKER="hq_nodered_acl_broker"
if [ ! -x "$NR_BROKER_BIN" ]; then
    skip "executable missing: $NR_BROKER_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; ACL broker on 1892 not started"
else
    NRA_WORKDIR="$BUILD_DIR/nodered_acl_broker"
    mkdir -p "$NRA_WORKDIR"
    cp "$PROJECT_DIR/tests/hq_nodered/nodered_acl.json" "$NRA_WORKDIR/acl.json"
    chmod 644 "$NRA_WORKDIR/acl.json"
    cat > "$NRA_WORKDIR/mosquitto.conf" <<EOF
listener 1892 0.0.0.0
allow_anonymous true
plugin /usr/lib/mosquitto_dynamic_security.so
plugin_opt_config_file /mosquitto/config/acl.json
EOF
    docker rm -f "$NR_ACL_BROKER" >/dev/null 2>&1
    if ! docker run -d --name "$NR_ACL_BROKER" \
        -p 1892:1892 \
        -v "$NRA_WORKDIR/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro" \
        -v "$NRA_WORKDIR/acl.json:/mosquitto/config/acl.json:ro" \
        "$BROKER_IMAGE" > "$NRA_WORKDIR/run.log" 2>&1; then
        skip "ACL broker container failed to start, port 1892 taken? see $NRA_WORKDIR/run.log"
    else
        sleep 2
        if ! docker ps --format '{{.Names}}' | grep -qx "$NR_ACL_BROKER"; then
            skip "ACL broker did not stay up; hq_nodered_broker_tests --acl not run"
        else
            nralog="$BUILD_DIR/nodered.acl.broker.log"
            (cd "$PROJECT_DIR" && \
                HQ_NODERED_BROKER_URL="mqtt://127.0.0.1:1892" \
                timeout 120 "$NR_BROKER_BIN" --acl) > "$nralog" 2>&1
            nra_rc=$?
            if [ "$nra_rc" -eq 77 ]; then
                skip "hq_nodered_broker_tests --acl found no broker (exit 77); not run"
            else
                validate_unity_result "hq_nodered_broker_tests --acl" \
                    "$NR_BROKER_BIN" "$nra_rc" "$nralog" 1
            fi
        fi
        docker rm -f "$NR_ACL_BROKER" >/dev/null 2>&1
    fi
fi

# -----------------------------------------------------------------------------
# 1g) Escape-room gateway and two POSIX CAN nodes on SocketCAN. The separate
# gateway profile supplies hq_nodered and both generated node identities. The
# test checks live publications and their retained replay for all three devices.
# -----------------------------------------------------------------------------
note "escape_room_broker_test — gateway and two CAN nodes on 127.0.0.1:1891"
ER_BROKER="hq_escape_room_broker"
ER_IFACE="${ER_CAN_IFACE:-vcan0}"
ER_BUILD_DIR="$BUILD_DIR/escape_room_gateway_profile"
if [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; escape-room broker on 1891 not started"
elif ! command -v mosquitto_sub >/dev/null 2>&1; then
    skip "mosquitto_sub unavailable; escape-room broker test not run"
elif ! command -v ip >/dev/null 2>&1 || ! ip link show "$ER_IFACE" >/dev/null 2>&1; then
    skip "SocketCAN interface $ER_IFACE unavailable; create it with 'ip link add dev $ER_IFACE type vcan && ip link set up dev $ER_IFACE'"
else
    mkdir -p "$ER_BUILD_DIR"
    if ! cmake -S "$PROJECT_DIR" -B "$ER_BUILD_DIR" \
        -DHQ_DEFCONFIG="$PROJECT_DIR/defconfig/escape_room_gateway.defconfig" \
        -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON \
        > "$ER_BUILD_DIR/configure.log" 2>&1; then
        bad "escape-room gateway profile configuration failed; see $ER_BUILD_DIR/configure.log"
    elif ! cmake --build "$ER_BUILD_DIR" --parallel 2 \
        --target escape_room_gateway escape_room_node \
        > "$ER_BUILD_DIR/build.log" 2>&1; then
        bad "escape-room broker executables failed to build; see $ER_BUILD_DIR/build.log"
    else
        mkdir -p "$ER_BUILD_DIR/broker"
        cat > "$ER_BUILD_DIR/broker/mosquitto.conf" <<EOF
listener 1891 0.0.0.0
allow_anonymous true
EOF
        docker rm -f "$ER_BROKER" >/dev/null 2>&1
        if ! docker run -d --name "$ER_BROKER" \
            -p 1891:1891 \
            -v "$ER_BUILD_DIR/broker/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro" \
            "$BROKER_IMAGE" > "$ER_BUILD_DIR/broker/run.log" 2>&1; then
            erwhy=$(grep -m1 -E '^docker: Error|Bind for' \
                "$ER_BUILD_DIR/broker/run.log" 2>/dev/null)
            skip "escape-room broker container failed to start, port 1891 taken? ${erwhy:-see $ER_BUILD_DIR/broker/run.log}"
        else
            sleep 2
            if ! docker ps --format '{{.Names}}' | grep -qx "$ER_BROKER"; then
                skip "escape-room broker did not stay up; broker test not run"
            else
                erlog="$BUILD_DIR/escape_room.broker.log"
                (cd "$PROJECT_DIR" && \
                    timeout 90 python3 \
                    "$PROJECT_DIR/tests/escape_room/escape_room_broker_test.py" \
                    --build-dir "$ER_BUILD_DIR" \
                    --broker-url "mqtt://127.0.0.1:1891" \
                    --interface "$ER_IFACE") > "$erlog" 2>&1
                er_rc=$?
                if [ "$er_rc" -eq 77 ]; then
                    skip "escape-room broker prerequisites unavailable; not run"
                elif [ "$er_rc" -eq 0 ]; then
                    ok "gateway and two CAN nodes published retained meta, availability and state"
                else
                    bad "escape-room broker test failed (exit $er_rc); see $erlog"
                    tail -n 40 "$erlog" | sed -e 's/^/         | /'
                fi
            fi
            docker rm -f "$ER_BROKER" >/dev/null 2>&1
        fi
    fi
fi

# -----------------------------------------------------------------------------
# 2) tb_reconnect_integration_tests — documented harness (broker + stop/start).
# -----------------------------------------------------------------------------
note "tb_reconnect_integration_tests — Mosquitto on 127.0.0.1:1884"
if [ ! -x "$RECON_BIN" ]; then
    skip "executable missing: $RECON_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; broker on 1884 not started"
else
    log="$BUILD_DIR/tb.reconnect.log"
    TB_IT_BUILD_DIR="$BUILD_DIR" bash \
        "$SCRIPT_DIR/thingboard_reconnect_integration_test.sh" > "$log" 2>&1
    rc=$?
    validate_unity_result "tb_reconnect_integration_tests" "$RECON_BIN" "$rc" "$log" 2
fi

# -----------------------------------------------------------------------------
# 3) tb_tls_integration_tests — documented harness (TLS endpoints 8885 / 8886).
# -----------------------------------------------------------------------------
note "tb_tls_integration_tests — TLS endpoints on localhost:8885 / 8886"
if [ ! -x "$TLS_BIN" ]; then
    skip "executable missing: $TLS_BIN"
elif [ "$docker_ok" -ne 1 ]; then
    skip "Docker unavailable; TLS endpoints not started"
elif [ "$openssl_ok" -ne 1 ]; then
    skip "openssl unavailable; TLS certificates cannot be generated"
else
    log="$BUILD_DIR/tb.tls.log"
    TB_TLS_IT_BUILD_DIR="$BUILD_DIR" bash \
        "$SCRIPT_DIR/thingboard_tls_integration_test.sh" > "$log" 2>&1
    rc=$?
    validate_unity_result "tb_tls_integration_tests" "$TLS_BIN" "$rc" "$log" 3
fi

# -----------------------------------------------------------------------------
# 4) Setup failures must be reported through Unity FAIL, not hidden counters.
# -----------------------------------------------------------------------------
note "setup-failure reporting (deliberate missing prerequisite must be a Unity FAIL)"
if [ ! -x "$TLS_BIN" ]; then
    skip "executable missing; setup-failure reporting not verified"
else
    nlog="$BUILD_DIR/setup.neg.log"
    (cd "$PROJECT_DIR" && timeout 20 "$TLS_BIN") > "$nlog" 2>&1
    nrc=$?
    if [ "$nrc" -ne 0 ]; then
        ok "broken-prerequisite run exits non-zero"
    else
        bad "broken-prerequisite run exited 0 (setup failure was not surfaced)"
    fi
    fail_lines="$(grep -cE ':[A-Za-z0-9_]+:FAIL:' "$nlog")"
    if [ "$fail_lines" -gt 0 ]; then
        ok "setup failure reported by Unity ($fail_lines FAIL lines)"
    else
        bad "no Unity FAIL line in broken-prerequisite output"
    fi
    if grep -qiE '^OK[[:space:]]*$' "$nlog"; then
        bad "negative run reported Unity OK despite broken prerequisites"
    else
        ok "negative run did not report Unity OK"
    fi
    if grep -qiE 'ALL TESTS PASSED' "$nlog"; then
        bad "negative run contains hidden 'ALL TESTS PASSED' counter"
    else
        ok "negative run contains no hidden pass counter"
    fi
fi

printf '\n==========================================\n'
printf 'VALIDATION SUMMARY: %d passed, %d failed, %d not-run (unavailable)\n' \
    "$pass" "$fail" "$skipped"
printf '==========================================\n'

[ "$fail" -eq 0 ] || exit 1
exit 0