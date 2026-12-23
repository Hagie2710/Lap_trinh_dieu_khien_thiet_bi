# WSL: bash run-all.sh  |  WSL offline: bash run-all.sh pack
# QEMU: sudo bash run-all.sh guest (from the unpacked guest archive)
set -euo pipefail
export LC_ALL=C
cd "$(dirname "$0")"
root=$PWD
out="$root/results"
record() {
    echo "$1 $2 $3"
    printf '%s\t%s\t%s\n' "$1" "$2" "$3" >> "$out/status.tsv"
}
run_case() {
    local id=$1 tag=$2 rc
    shift 2
    echo "RUN $id $tag"
    if "$@"; then
        record "$id" PASS "$tag"
    else
        rc=$?
        record "$id" FAIL "$tag rc=$rc"
        return "$rc"
    fi
}

# Only the build machine needs a compiler, kernel tree and static libc.
build_guest() {
    local dest=$1 machine
    case "$ARCH" in
        x86|x86_64) machine='X86-64'; echo x86_64 > "$dest/target.arch" ;;
        arm64) machine='AArch64'; echo aarch64 > "$dest/target.arch" ;;
        *) echo "Unsupported target $ARCH"; return 2 ;;
    esac
    mkdir "$dest/good" "$dest/bad"
    cp sbpipe.c Makefile "$dest/good/"
    cp sbpipe.c Makefile "$dest/bad/"
    local -a args
    read -r -a args <<< "${KERNEL_ARGS:-}"
    make --no-print-directory -s -C "$KDIR" "${args[@]}" kernelrelease > "$dest/kernel.release"
    echo "Target: $(cat "$dest/target.arch") $(cat "$dest/kernel.release")"

    make -C "$dest/good" W=1 KCFLAGS=-Werror 2>&1 | tee "$dest/build.log"
    "${CROSS_COMPILE}gcc" -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -static -pthread \
        test_sbpipe.c -o "$dest/test_sbpipe" 2>&1 | tee -a "$dest/build.log"
    make -C "$dest/bad" W=1 KCFLAGS="-Werror -DSBPIPE_NEGATIVE_TEST" \
        2>&1 | tee "$dest/build-mutant.log"
    if grep -Ei '(^|[[:space:]])warning(s)?:' "$dest/build.log" "$dest/build-mutant.log"; then
        echo "Build warnings detected"
        return 1
    fi
    cp "$dest/good/sbpipe.ko" "$dest/"
    cp "$dest/bad/sbpipe.ko" "$dest/sbpipe_bad.ko"
    if cmp -s "$dest/sbpipe.ko" "$dest/sbpipe_bad.ko"; then
        echo "Negative module is identical to the normal one"
        return 1
    fi
    cp run-all.sh "$dest/"
    sha256sum sbpipe.c test_sbpipe.c Makefile run-all.sh > "$dest/sources.sha256"
    (
        cd "$dest"
        for elf in sbpipe.ko sbpipe_bad.ko test_sbpipe; do
            readelf -h "$elf" | grep -E "Machine:.*$machine" || {
                echo "Wrong architecture: $elf"; exit 1; }
        done
        sha256sum sbpipe.ko sbpipe_bad.ko test_sbpipe run-all.sh target.arch kernel.release \
            build.log build-mutant.log sources.sha256 > binaries.sha256
        tar -czf guest.tar.gz sbpipe.ko sbpipe_bad.ko test_sbpipe run-all.sh \
            target.arch kernel.release build.log build-mutant.log sources.sha256 binaries.sha256
    )
}

run_from_wsl() {
    local mode=$1 guest=${GUEST:-student@localhost} port=${PORT:-2222}
    local id remote option rc=0
    [[ "$root" != *[[:space:]]* ]] || { echo "Use a WSL project path without spaces"; return 2; }
    export KDIR=${KDIR:-"$HOME/linux-5.15.163"}
    KDIR=$(realpath "$KDIR")
    [[ -f "$KDIR/.config" ]] || { echo "Missing guest kernel config at $KDIR/.config"; return 2; }
    [[ -f "$KDIR/Makefile" && -s "$KDIR/Module.symvers" ]] || {
        echo "Build the guest kernel and modules first"; return 2; }
    grep -Eq '^CONFIG_(ARM64|X86_64)=y$' "$KDIR/.config" || {
        echo "Expected an ARM64 or x86_64 kernel"; return 2; }
    for option in CONFIG_MODULES CONFIG_MODULE_UNLOAD; do
        grep -qx "$option=y" "$KDIR/.config" || { echo "Enable $option"; return 2; }
    done
    # Lab 4 kernels can get -edu from .config or from the build command.
    if [[ -z ${KERNEL_ARGS+x} ]] && grep -qx 'CONFIG_LOCALVERSION=""' "$KDIR/.config" &&
       grep -sqF 'UTS_RELEASE "5.15.163-edu"' "$KDIR/include/generated/utsrelease.h"; then
        export KERNEL_ARGS=LOCALVERSION=-edu
    fi
    if grep -sqx 'CONFIG_ARM64=y' "$KDIR/.config"; then
        export ARCH=${ARCH:-arm64} CROSS_COMPILE=${CROSS_COMPILE-aarch64-linux-gnu-}
    else
        export ARCH=${ARCH:-x86_64} CROSS_COMPILE=${CROSS_COMPILE-}
    fi
    command -v "${CROSS_COMPILE}gcc" >/dev/null || {
        echo "Missing ${CROSS_COMPILE}gcc in WSL"; return 2; }
    work=$(mktemp -d)
    trap 'rm -rf -- "$work"' EXIT
    build_guest "$work"
    if [[ $mode == pack ]]; then
        cp "$work/guest.tar.gz" sbpipe-guest.tar.gz
        echo "Ready to transfer: $root/sbpipe-guest.tar.gz"
        return
    fi
    id="$(date -u +%Y%m%dT%H%M%SZ)-$$"
    remote="sbpipe-$id"
    echo "Guest: $guest (port $port), directory: ~/$remote"
    ssh -p "$port" "$guest" "mkdir -m 700 '$remote'"
    scp -P "$port" "$work/guest.tar.gz" "$guest:$remote/guest.tar.gz"
    ssh -tt -p "$port" "$guest" \
        "cd '$remote' && tar -xzf guest.tar.gz && sudo bash ./run-all.sh guest" || rc=$?
    mkdir -p "$root/results"
    if ! scp -r -P "$port" "$guest:$remote/results" "$root/results/$id"; then
        echo "Retrieve the guest logs manually from ~/$remote/results"
        return 1
    fi
    echo "WSL results: $root/results/$id"
    if ((rc)); then return "$rc"; fi
    python3 report.py --check --results "$root/results/$id"
    printf 'PASS T00-T15 | results/%s\n' "$id"
}

guest_checks() {
    [[ $(uname -m) == "$(cat target.arch)" ]] || {
        echo "Architecture mismatch: guest $(uname -m), built for $(cat target.arch)"; return 2; }
    [[ $(nproc) -ge 2 ]] || { echo "Use -smp 4 (at least two vCPUs)"; return 2; }
    [[ $(uname -r) == "$(cat kernel.release)" ]] || {
        echo "Release mismatch: guest $(uname -r), built for $(cat kernel.release)"; return 2; }
    [[ ! -e /sys/module/sbpipe && ! -e /sys/class/sbpipe &&
       ! -e /dev/sbpipe0 && ! -e /dev/sbpipe1 ]] || {
        echo "Existing sbpipe module or nodes detected"; return 2; }
    [[ -r /dev/kmsg && -w /dev/kmsg ]] || { echo "Guest requires /dev/kmsg"; return 2; }
    for cmd in timeout insmod rmmod awk grep sha256sum stat dmesg; do
        command -v "$cmd" >/dev/null || { echo "Missing $cmd"; return 2; }
    done
    sha256sum -c binaries.sha256 || return 2
    if grep -Ei '(^|[[:space:]])warning(s)?:' build.log build-mutant.log; then return 1; fi
}

settle() {
    if command -v udevadm >/dev/null; then udevadm settle --timeout=15; fi
}

load_ko() {
    local ko=$1 cap=$2 major i
    shift 2
    insmod "$ko" "$@" || return 1
    owned=1
    settle || return 1
    [[ -c /dev/sbpipe0 && -c /dev/sbpipe1 ]] || return 1
    [[ $(cat /sys/module/sbpipe/parameters/capacity) == "$cap" ]] || return 1
    major=$(awk '$2=="sbpipe" {print $1}' /proc/devices)
    [[ $major =~ ^[0-9]+$ ]] || return 1
    for i in 0 1; do
        [[ $(cat "/sys/class/sbpipe/sbpipe$i/dev") == "$major:$i" ]] || return 1
        [[ $(stat -Lc '%t:%T' "/dev/sbpipe$i") == "$(printf '%x:%x' "$major" "$i")" ]] || return 1
    done
    echo "devices /dev/sbpipe{0,1} major=$major capacity=$cap"
}

removed() {
    [[ ! -e /dev/sbpipe0 && ! -e /dev/sbpipe1 && ! -e /sys/class/sbpipe &&
       ! -e /sys/module/sbpipe ]] || return 1
    awk '$2=="sbpipe"{found=1} END{exit found ? 1 : 0}' /proc/devices
}

unload_ko() {
    rmmod sbpipe || return 1
    owned=0
    settle || return 1
    removed || return 1
    echo "module, nodes, class and numbers released"
}

lifetime() {
    local held
    exec {held}<>/dev/sbpipe0 || return 1
    if rmmod sbpipe; then exec {held}>&-; return 1; fi
    exec {held}>&-
    [[ -e /sys/module/sbpipe ]] || return 1
    unload_ko
}

size_boundary() {
    if insmod ./sbpipe.ko capacity=63; then owned=1; return 1; fi
    removed || return 1
    load_ko ./sbpipe.ko 64 capacity=64 || return 1
    timeout -k 3 30 ./test_sbpipe T03 64 || return 1
    unload_ko
}

negative() {
    local rc=0
    load_ko ./sbpipe_bad.ko 4096 || return 1
    timeout -k 3 25 ./test_sbpipe T04 4096 > "$out/mutant.log" 2>&1 || rc=$?
    cat "$out/mutant.log"
    echo "mutant exit=$rc; expected 42"
    [[ $rc == 42 ]] && grep -Fq 'FAIL T04 reader/writer made no progress' "$out/mutant.log" || return 1
    unload_ko
}

suite() (
    set -euo pipefail
    owned=0
    watcher=''
    token="sbpipe-end-$$-$RANDOM"
    finalize() {
        local rc=$? wr=0 i
        trap - EXIT
        set +e
        if ((owned)); then unload_ko || rc=1; fi
        if [[ -n $watcher ]]; then
            printf '<6>%s\n' "$token" > /dev/kmsg || wr=1
            for ((i=0;i<200;i++)); do
                kill -0 "$watcher" 2>/dev/null || break
                sleep .05
            done
            if kill -0 "$watcher" 2>/dev/null; then kill "$watcher"; wr=1; fi
            wait "$watcher" || wr=1
            dmesg > "$out/dmesg.log" || wr=1
            [[ -s "$out/dmesg.log" && -s "$out/kmsg.raw" ]] || wr=1
            grep -Fq "$token" "$out/dmesg.log" || wr=1
            grep -Fq "sbpipe: ready major=" "$out/kmsg.raw" || wr=1
            if ((wr)); then
                record T13 FAIL "kernel log or monitor error"
                rc=1
            else
                record T13 PASS "live kernel log + full dmesg"
            fi
        fi
        echo "suite_exit=$rc"
        exit "$rc"
    }
    trap finalize EXIT
    trap 'exit 130' INT TERM
    {
        uname -srmo
        printf 'online='; grep -c '^processor' /proc/cpuinfo || true
        printf 'available='; nproc
        cat /proc/version
        if [[ -r /etc/os-release ]]; then cat /etc/os-release; fi
        if [[ -r /proc/device-tree/compatible ]]; then
            tr '\0' '\n' < /proc/device-tree/compatible
        fi
        if [[ -r /proc/config.gz ]] && command -v zcat >/dev/null; then
            zcat /proc/config.gz | grep -E 'CONFIG_(SMP|LOCKDEP|PROVE_LOCKING|DEBUG_ATOMIC_SLEEP)=' || true
        fi
    } | tee "$out/platform.log"
    run_case T00 build guest_checks
    run_case T00 userspace-build test -x ./test_sbpipe
    ./test_sbpipe watch "$token" &
    watcher=$!
    for ((i=0;i<200;i++)); do
        [[ -e "$out/watch.ready" ]] && break
        kill -0 "$watcher"
        sleep .05
    done
    test -e "$out/watch.ready"
    printf '<6>sbpipe-suite-begin\n' > /dev/kmsg
    run_case T14 capacity-63-and-64 size_boundary
    for cap in 4096 97; do
        args=()
        if [[ $cap == 97 ]]; then args=(capacity=97); fi
        run_case T00 "registration capacity=$cap" load_ko ./sbpipe.ko "$cap" "${args[@]}"
        # T08 must see head == 0 to make the second copy fault after wrap.
        for id in T08 T01 T02 T03 T04 T05 T06 T07 T09 T15; do
            run_case "$id" "capacity=$cap" timeout -k 3 30 ./test_sbpipe "$id" "$cap"
        done
        if [[ $cap == 4096 ]]; then run_case T10 60s timeout -k 5 160 ./test_sbpipe T10; fi
        run_case T11 "lifetime capacity=$cap" lifetime
    done
    run_case T12 negative-control negative
)

run_in_guest() {
    [[ $EUID == 0 ]] || { echo "Use sudo inside QEMU"; return 2; }
    mkdir -m 700 "$out" || { echo "Use a fresh directory for each run"; return 2; }
    cp build.log build-mutant.log sources.sha256 binaries.sha256 kernel.release target.arch "$out/"
    touch "$out/status.tsv"
    set +e
    suite 2>&1 | tee "$out/test.log"
    codes=("${PIPESTATUS[@]}")
    set -e
    local rc=${codes[0]}
    if ((codes[1])); then rc=1; fi
    if [[ -n ${SUDO_UID:-} ]]; then chown -R "$SUDO_UID:$SUDO_GID" "$out"; fi
    echo "QEMU results: $out | exit=$rc"
    return "$rc"
}

case ${1:-test} in
    guest) run_in_guest ;;
    test|pack) run_from_wsl "${1:-test}" ;;
    *) echo "Usage: bash run-all.sh [test|pack|guest]"; exit 2 ;;
esac
