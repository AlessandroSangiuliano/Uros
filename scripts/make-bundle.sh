#!/usr/bin/env bash
# ==========================================================================
# make-bundle.sh — Creates the stage-1 multiboot bundle for Uros (Issue #186).
#
# The bundle is a flat name->bytes archive that the kernel passes to the
# bootstrap server as the second multiboot module (mod[1]).  It holds the
# bootstrap.conf and the binaries/modules needed before the
# block_device_server is up (stage-0), so bootstrap.c no longer has to rely
# on the in-kernel IDE driver to read /mach_servers/.
#
# Usage:
#   ./scripts/make-bundle.sh                  # default output
#   ./scripts/make-bundle.sh -o bundle.bin    # custom output path
#   ./scripts/make-bundle.sh --bench all ...  # pass suites to ipc_bench
# ==========================================================================
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Overridable, like run-qemu.sh: a measurement must be able to run against a
# tree nobody else is rebuilding (#485).  ⚠️ It has to be honoured in EVERY
# script the run touches -- run-qemu.sh alone was not enough, and the first
# attempt booted a kernel from the measurement tree with a bundle from the
# working one.
BUILD_DIR="${UROS_BUILD_DIR:-$REPO_ROOT/uros/build}"
# #404: the build stamps its target arch; uname -m names the HOST
ARCH="$(cat "$BUILD_DIR/uros-arch" 2>/dev/null || uname -m)"

BUNDLE_OUT="$BUILD_DIR/bootstrap.bundle"
MKBUNDLE="$BUILD_DIR/tools/mkbundle"
BENCH_ARGS=""
MINIMAL=0
DISKLESS=0
WITH_CONSOLE=0

while [ $# -gt 0 ]; do
    case "$1" in
        -o) BUNDLE_OUT="$2"; shift 2 ;;
        --bench)
            shift
            while [ $# -gt 0 ] && [ "${1#-}" = "$1" ]; do
                BENCH_ARGS="$BENCH_ARGS $1"
                shift
            done
            ;;
        --minimal)
            MINIMAL=1; shift ;;
        --diskless)
            DISKLESS=1; shift ;;
        --with-console)
            WITH_CONSOLE=1; shift ;;
        -h|--help)
            echo "Usage: $0 [-o output.bundle] [--bench suite ...] [--minimal] [--diskless]"
            echo "  --minimal: skip test/bench tasks (ipc_bench, pthread_test, cap_test,"
            echo "             kernel242_test, sig_test, gpustat) from bootstrap.conf"
            echo "  --diskless: run ipc_bench in stage-1 (before block_device_server) so the"
            echo "              IPC suite completes without a boot disk (#344, omen USB boot)"
            exit 0
            ;;
        *) echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

if [ ! -x "$MKBUNDLE" ]; then
    echo "ERROR: mkbundle not found: $MKBUNDLE"
    echo "  Build with: cd $BUILD_DIR && ninja mkbundle"
    exit 1
fi

SBIN="$BUILD_DIR/export/uros/$ARCH/user/sbin"
MANIFESTS="$BUILD_DIR/export/uros/$ARCH/user/manifests"

# #216 v2.1: compiled per-server manifests (.cmf TLV) that bootstrap
# hands to cap_server at task_create time.  Optional — servers
# without a .cmf fall back to the legacy permissive cap_server path.
HELLO_SERVER_CMF="$MANIFESTS/hello_server.cmf"
# #432: cap_test is the first task whose manifest REFUSES it something — see
# src/tests/cap_test/cap_test.manifest.  Shipped on both targets, out of the
# same export directory, so the two bundles carry the same bytes.
CAP_TEST_CMF="$MANIFESTS/cap_test.cmf"
DMA_RECLAIM_CMF="$MANIFESTS/dma_reclaim_test.cmf"
# #511: the task that drives the disks, and the root that provisions everyone
# else.  Both had no policy file, so neither ever reached the manifest check --
# and with the permissive path gone, a task with no per-task cap port is
# refused.  On this target the bundle is assembled here rather than by CMake,
# so a manifest added there is not shipped here unless it is named here too.
BDS_CMF="$MANIFESTS/block_device_server.cmf"
BOOTSTRAP_CMF="$MANIFESTS/bootstrap.cmf"
# #511: and the two servers that only run on THIS target, which is why the
# census taken on x86-64 could not see them.  default_pager opens its backing
# store and ext_server mounts the root; both were refused the first boot after
# the permissive path went, and the root filesystem is what the rest of the
# boot stands on.  (ext_server has run on x86-64 as well since #498; the
# census was taken before that.)
DEFAULT_PAGER_CMF="$MANIFESTS/default_pager.cmf"
EXT_SERVER_CMF="$MANIFESTS/ext_server.cmf"
# #511: and the display server, which claims a display-class device so the
# kernel will map the legacy VGA text window at 0xB8000 for it.
GPU_SERVER_CMF="$MANIFESTS/gpu_server.cmf"
# #744: and the keyboard and serial server, whose subscription to revocation
# notices is a permission now -- with no policy file it has no per-task port
# to ask on, and a revoked token would go on receiving keys.
CHAR_SERVER_CMF="$MANIFESTS/char_server.cmf"
# #744: and the benchmark, whose raw disk suite needs a block-device capability.
IPC_BENCH_CMF="$MANIFESTS/ipc_bench.cmf"
# #716: and the /proc server -- the name server checks a mount in only for a
# task that shows a capability for its prefix.
PROC_SERVER_CMF="$MANIFESTS/proc_server.cmf"
# #511: and the scanner, which holds the BUS rather than a device -- the only
# task in the tree that reads configuration space it has not claimed.
HAL_SERVER_CMF="$MANIFESTS/hal_server.cmf"
# #204: and gpustat, whose capability for gpu_server's counters a manifest
# grants now -- RESOURCE_GPU is a type cap_server models.
GPUSTAT_CMF="$MANIFESTS/gpustat.cmf"
IRQ_CLAIM_CMF="$MANIFESTS/irq_claim_test.cmf"

NAME_SERVER="$SBIN/name_server"
CAP_SERVER="$SBIN/cap_server"
CAP_TEST="$SBIN/cap_test"
IRQ_CLAIM_TEST="$SBIN/irq_claim_test"
HAL_BAR_TEST="$SBIN/hal_bar_test"
# #498: a file one target writes and the other reads.
XFILE_TEST="$SBIN/xfile_test"
MSG_SERVER_TEST="$SBIN/msg_server_test"
FPERR_TEST="$SBIN/fperr_test"
DMA_RECLAIM_TEST="$SBIN/dma_reclaim_test"
GPUSTAT="$SBIN/gpustat"
HAL_SERVER="$SBIN/hal_server"
BLOCK_DEVICE_SERVER="$SBIN/block_device_server"
DEFAULT_PAGER="$SBIN/default_pager"
HELLO_SERVER="$SBIN/hello_server"
IPC_BENCH="$SBIN/ipc_bench"
EXT2_SERVER="$SBIN/ext_server"
PTHREAD_TEST="$SBIN/pthread_test"
EXEC_SERVER="$SBIN/exec_server"
HELLO_EXEC="$SBIN/hello_exec"
PROC_SERVER="$SBIN/proc_server"
KERNEL242_TEST="$SBIN/kernel242_test"
SIG_TEST="$SBIN/sig_test"

HAL_PCI_SCAN_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/hal/pci_scan.so"
AHCI_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/block/ahci.so"
VIRTIO_BLK_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/block/virtio_blk.so"
GPU_SERVER="$SBIN/gpu_server"
GPU_VGA_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/gpu/vga.so"
CHAR_SERVER="$SBIN/char_server"
CHAR_PS2_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/char/ps2.so"
CHAR_UART_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/char/uart.so"
CHAR_PS2_MOUSE_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/char/ps2_mouse.so"
CHAR_CONSOLE_MODULE="$BUILD_DIR/export/uros/$ARCH/user/modules/char/console.so"

REQUIRED_FILES=(
    "$NAME_SERVER" "$HAL_SERVER" "$BLOCK_DEVICE_SERVER"
    "$DEFAULT_PAGER" "$HELLO_SERVER" "$IPC_BENCH"
    "$EXT2_SERVER" "$PTHREAD_TEST"
    "$HAL_PCI_SCAN_MODULE" "$AHCI_MODULE" "$VIRTIO_BLK_MODULE"
)
# gpu_server is optional in 0.1.0 (OSFMK_BUILD_GPU_SERVER off by default)
[ -f "$GPU_SERVER" ] && REQUIRED_FILES+=("$GPU_SERVER" "$GPU_VGA_MODULE")
for f in "${REQUIRED_FILES[@]}"; do
    if [ ! -f "$f" ]; then
        echo "ERROR: missing file: $f"
        exit 1
    fi
done

# bootstrap.conf — same content as make-disk-image.sh, because the stage-0
# personality must be indistinguishable from the stage-2 one.
BOOTSTRAP_CONF=$(mktemp)
trap 'rm -f "$BOOTSTRAP_CONF"' EXIT

CAP_SERVER_CONF_LINE=""
[ -f "$CAP_SERVER" ] && CAP_SERVER_CONF_LINE="cap_server cap_server"
CAP_TEST_CONF_LINE=""
[ -f "$CAP_TEST" ] && CAP_TEST_CONF_LINE="-H -D cap_test cap_test"
# #457: claims an interrupt line and gives it back.  ⚠️ On a kernel where
# the release halts, nothing after its FIRST line is ever printed -- so a
# failure here is a missing log rather than a wrong one.
IRQ_CLAIM_TEST_CONF_LINE=""
[ -f "$IRQ_CLAIM_TEST" ] && IRQ_CLAIM_TEST_CONF_LINE="-D irq_claim_test irq_claim_test"

# #427: what the HAL says about BARs.  After block_device_server, so the rescan
# it issues happens with two controllers BOUND -- which is the state a rescan
# that touched devices would damage, and the only state in which "it does not"
# is worth measuring.
HAL_BAR_TEST_CONF_LINE=""
[ -f "$HAL_BAR_TEST" ] && HAL_BAR_TEST_CONF_LINE="-D hal_bar_test hal_bar_test"

# #515: an unmasked arithmetic error must reach the thread that caused it.
# TWO lines and a single binary: the arms are told apart by argv.
# They are two separate RUNS because the SIMD arm leaves its own thread
# parked inside a second exception_raise(), and in one and the same task the
# next arm would take that message for its own.
#
# ⚠️ At the end, right before ush: on the kernel #515 starts from, the SIMD arm
# PANICS, so everything else must already have passed.
FPERR_TEST_X87_CONF_LINE=""
FPERR_TEST_SSE_CONF_LINE=""
if [ -f "$FPERR_TEST" ]; then
    FPERR_TEST_X87_CONF_LINE="fperr_test fperr_test x87"
    FPERR_TEST_SSE_CONF_LINE="fperr_test fperr_test sse"
fi
# #513: the same binary TWICE -- the first fills the DMA regions table and DIES
# holding it, the second finds it handed back by the kernel.  A return is not
# shown by an absence: someone else has to be given it.
#
# 🔴 AFTER hal_server and BEFORE block_device_server, decided from both sides:
# the first of the two must die as a DRIVER -- it registers, claims the host
# bridge and reports it -- so before the hal it would have nobody to register
# with; and it takes EVERY free DMA slot, so after the block server it would
# starve whoever really uses the disk.  The two `-w' serialize the pair.
DMA_RECLAIM_CONF_LINES=""
[ -f "$DMA_RECLAIM_TEST" ] && DMA_RECLAIM_CONF_LINES="-D dma_reclaim_test dma_reclaim_test holder
-D dma_reclaim_test dma_reclaim_test check"
# #498: the MIRROR of the x86-64 bundle's two lines -- this target reads the
# file x86-64 wrote on /mnt/disk2 and leaves its own for x86-64 to read.  Both
# say NOT ASKED on a boot without a second AHCI disk; run-qemu.sh
# --ahci2-image attaches the one an x86-64 boot left behind.  The writer's line
# has -H, as x86-64's: its [11] finds ext_server among the tasks the master
# host port lists, and asks the kernel its size (#996).
XFILE_CONF_LINES=""
[ -f "$XFILE_TEST" ] && XFILE_CONF_LINES="xfile_test xfile_test read /mnt/disk2/from_x86_64.dat
-H xfile_test xfile_test write /mnt/disk2/from_i386.dat"
# #583: libmach's mach_msg_server asked directly -- a right the server kept
# must survive its next message.  Needs nothing but libmach and a thread.
MSG_SERVER_TEST_CONF_LINE=""
[ -f "$MSG_SERVER_TEST" ] && MSG_SERVER_TEST_CONF_LINE="msg_server_test msg_server_test"
KERNEL242_TEST_CONF_LINE=""
[ -f "$KERNEL242_TEST" ] && KERNEL242_TEST_CONF_LINE="-H -D kernel242_test kernel242_test"
SIG_TEST_CONF_LINE=""
[ -f "$SIG_TEST" ] && SIG_TEST_CONF_LINE="sig_test sig_test"
EXEC_SERVER_CONF_LINE=""
[ -f "$EXEC_SERVER" ] && EXEC_SERVER_CONF_LINE="exec_server exec_server"
PROC_SERVER_CONF_LINE=""
[ -f "$PROC_SERVER" ] && PROC_SERVER_CONF_LINE="-H proc_server proc_server"
GPUSTAT_CONF_LINE=""
[ -f "$GPUSTAT" ] && GPUSTAT_CONF_LINE="gpustat gpustat"
# ush (#275.5): kept off the bundle (no `ARGS+=` entry below) so it
# always loads from /dev/boot_device/mach_servers/ush on disk.  The
# bootstrap.conf line still names it as a stage-2 task; bootstrap's
# fallback path picks it up from the disk fs.
#
# #365: the virtual_terminal_server, when built, takes ush's stage-2 launch
# slot and forks ush onto each VT.  Like ush it is kept off the bundle and
# loaded from disk; only the launch line changes.
USH="$SBIN/ush"
VTS="$SBIN/virtual_terminal_server"
USH_CONF_LINE=""
if [ -f "$VTS" ]; then
    USH_CONF_LINE="virtual_terminal_server virtual_terminal_server"
elif [ -f "$USH" ]; then
    USH_CONF_LINE="ush ush"
fi

GPU_SERVER_CONF_LINE=""
[ -f "$GPU_SERVER" ] && GPU_SERVER_CONF_LINE="-D gpu_server gpu_server"
CHAR_SERVER_CONF_LINE=""
[ -f "$CHAR_SERVER" ] && CHAR_SERVER_CONF_LINE="-D char_server char_server"

if [ "$MINIMAL" = "1" ]; then
    HELLO_SERVER_LINE=""
    IPC_BENCH_LINE=""
    PTHREAD_TEST_LINE=""
    CAP_TEST_CONF_LINE=""
    IRQ_CLAIM_TEST_CONF_LINE=""
    HAL_BAR_TEST_CONF_LINE=""
    DMA_RECLAIM_CONF_LINES=""
    XFILE_CONF_LINES=""
    MSG_SERVER_TEST_CONF_LINE=""
    KERNEL242_TEST_CONF_LINE=""
    SIG_TEST_CONF_LINE=""
    FPERR_TEST_X87_CONF_LINE=""
    FPERR_TEST_SSE_CONF_LINE=""
    GPUSTAT_CONF_LINE=""
else
    HELLO_SERVER_LINE="hello_server hello_server"
    IPC_BENCH_LINE="-H ipc_bench ipc_bench${BENCH_ARGS}"
    PTHREAD_TEST_LINE="pthread_test pthread_test"
fi

# #344: diskless bench.  bootstrap.c blocks at stage-2 waiting for the boot
# disk immediately after launching block_device_server, so any task listed
# after it (ipc_bench included) never runs without a disk.  In --diskless mode
# run ipc_bench in stage-1, ahead of block_device_server, so the IPC suite
# completes from RAM on a USB boot (omen, #332); its disk-I/O sub-bench
# self-skips when no ext_server/disk is present.
IPC_BENCH_STAGE1_LINE=""
if [ "$DISKLESS" = "1" ]; then
    IPC_BENCH_STAGE1_LINE="$IPC_BENCH_LINE"
    IPC_BENCH_LINE=""
fi

# ⚠️ The name server does NOT carry a `-w' flag here: bootstrap waits for it
# by itself (#492).  The decision lives in parse_config_file(), because this
# file is one of FOUR that write the same line.
cat > "$BOOTSTRAP_CONF" <<CONF
name_server name_server
${CAP_SERVER_CONF_LINE}
${GPU_SERVER_CONF_LINE}
${CHAR_SERVER_CONF_LINE}
-D hal_server hal_server
${DMA_RECLAIM_CONF_LINES}
${IPC_BENCH_STAGE1_LINE}
-D block_device_server block_device_server
-H default_pager default_pager disk0c
${HELLO_SERVER_LINE}
-D ext_server ext_server
${XFILE_CONF_LINES}
${EXEC_SERVER_CONF_LINE}
${PROC_SERVER_CONF_LINE}
${IPC_BENCH_LINE}
${PTHREAD_TEST_LINE}
${MSG_SERVER_TEST_CONF_LINE}
${CAP_TEST_CONF_LINE}
${IRQ_CLAIM_TEST_CONF_LINE}
${HAL_BAR_TEST_CONF_LINE}
${KERNEL242_TEST_CONF_LINE}
${SIG_TEST_CONF_LINE}
${GPUSTAT_CONF_LINE}
${FPERR_TEST_X87_CONF_LINE}
${FPERR_TEST_SSE_CONF_LINE}
${USH_CONF_LINE}
CONF

ARGS=(-o "$BUNDLE_OUT")
ARGS+=("bootstrap.conf:$BOOTSTRAP_CONF")
ARGS+=("name_server:$NAME_SERVER")
[ -f "$DMA_RECLAIM_TEST" ] && ARGS+=("dma_reclaim_test:$DMA_RECLAIM_TEST")
[ -f "$CAP_SERVER" ] && ARGS+=("cap_server:$CAP_SERVER")
ARGS+=("hal_server:$HAL_SERVER")
ARGS+=("block_device_server:$BLOCK_DEVICE_SERVER")
ARGS+=("default_pager:$DEFAULT_PAGER")
ARGS+=("hello_server:$HELLO_SERVER")
[ -f "$HELLO_SERVER_CMF" ] && ARGS+=("hello_server.cmf:$HELLO_SERVER_CMF")
[ -f "$CAP_TEST_CMF" ] && ARGS+=("cap_test.cmf:$CAP_TEST_CMF")
[ -f "$DMA_RECLAIM_CMF" ] && ARGS+=("dma_reclaim_test.cmf:$DMA_RECLAIM_CMF")
[ -f "$BDS_CMF" ] && ARGS+=("block_device_server.cmf:$BDS_CMF")
[ -f "$BOOTSTRAP_CMF" ] && ARGS+=("bootstrap.cmf:$BOOTSTRAP_CMF")
[ -f "$DEFAULT_PAGER_CMF" ] && ARGS+=("default_pager.cmf:$DEFAULT_PAGER_CMF")
[ -f "$EXT_SERVER_CMF" ] && ARGS+=("ext_server.cmf:$EXT_SERVER_CMF")
[ -f "$GPU_SERVER_CMF" ] && ARGS+=("gpu_server.cmf:$GPU_SERVER_CMF")
[ -f "$HAL_SERVER_CMF" ] && ARGS+=("hal_server.cmf:$HAL_SERVER_CMF")
[ -f "$IRQ_CLAIM_CMF" ] && ARGS+=("irq_claim_test.cmf:$IRQ_CLAIM_CMF")
ARGS+=("ipc_bench:$IPC_BENCH")
[ -f "$IPC_BENCH_CMF" ] && ARGS+=("ipc_bench.cmf:$IPC_BENCH_CMF")
ARGS+=("ext_server:$EXT2_SERVER")
ARGS+=("pthread_test:$PTHREAD_TEST")
[ -f "$EXEC_SERVER" ] && ARGS+=("exec_server:$EXEC_SERVER")
[ -f "$PROC_SERVER" ] && ARGS+=("proc_server:$PROC_SERVER")
[ -f "$PROC_SERVER_CMF" ] && ARGS+=("proc_server.cmf:$PROC_SERVER_CMF")
[ -f "$CAP_TEST" ] && ARGS+=("cap_test:$CAP_TEST")
[ -f "$IRQ_CLAIM_TEST" ] && ARGS+=("irq_claim_test:$IRQ_CLAIM_TEST")
[ -f "$HAL_BAR_TEST" ] && ARGS+=("hal_bar_test:$HAL_BAR_TEST")
[ -f "$XFILE_TEST" ] && ARGS+=("xfile_test:$XFILE_TEST")
[ -f "$MSG_SERVER_TEST" ] && ARGS+=("msg_server_test:$MSG_SERVER_TEST")
[ -f "$FPERR_TEST" ] && ARGS+=("fperr_test:$FPERR_TEST")
[ -f "$KERNEL242_TEST" ] && ARGS+=("kernel242_test:$KERNEL242_TEST")
[ -f "$SIG_TEST" ] && ARGS+=("sig_test:$SIG_TEST")
[ -f "$GPUSTAT" ] && ARGS+=("gpustat:$GPUSTAT")
[ -f "$GPUSTAT_CMF" ] && ARGS+=("gpustat.cmf:$GPUSTAT_CMF")
ARGS+=("modules/hal/pci_scan.so:$HAL_PCI_SCAN_MODULE")
ARGS+=("modules/block/ahci.so:$AHCI_MODULE")
ARGS+=("modules/block/virtio_blk.so:$VIRTIO_BLK_MODULE")
if [ -f "$GPU_SERVER" ]; then
    ARGS+=("gpu_server:$GPU_SERVER")
    ARGS+=("modules/gpu/vga.so:$GPU_VGA_MODULE")
fi
if [ -f "$CHAR_SERVER" ]; then
    ARGS+=("char_server:$CHAR_SERVER")
    [ -f "$CHAR_SERVER_CMF" ]       && ARGS+=("char_server.cmf:$CHAR_SERVER_CMF")
    [ -f "$CHAR_PS2_MODULE" ]       && ARGS+=("modules/char/ps2.so:$CHAR_PS2_MODULE")
    [ -f "$CHAR_UART_MODULE" ]      && ARGS+=("modules/char/uart.so:$CHAR_UART_MODULE")
    [ -f "$CHAR_PS2_MOUSE_MODULE" ] && ARGS+=("modules/char/ps2_mouse.so:$CHAR_PS2_MOUSE_MODULE")
    # #363: the on-screen console TTY ships only when explicitly asked
    # (--with-console).  Without it ush binds the UART TTY and the serial
    # console behaves exactly as before — headless/bench boots untouched.
    if [ "$WITH_CONSOLE" = "1" ] && [ -f "$CHAR_CONSOLE_MODULE" ]; then
        ARGS+=("modules/char/console.so:$CHAR_CONSOLE_MODULE")
    fi
fi

"$MKBUNDLE" "${ARGS[@]}"

echo "Bundle: $BUNDLE_OUT ($(stat -c%s "$BUNDLE_OUT") bytes)"
