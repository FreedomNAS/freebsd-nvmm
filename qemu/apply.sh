#!/bin/sh
# Adds nvmm-pci-passthru (PORTING.md section 16) to a QEMU source tree that
# already has the port's NVMM patches: copies nvmm-pt.c and nvmm-pt.h into
# target/i386/nvmm, builds them with the accelerator, and exports the
# machine from nvmm-all.c. Usage: apply.sh /path/to/qemu-11.1.2
set -eu
Q="$1"
HERE="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
cp "$HERE/nvmm-pt.c" "$HERE/nvmm-pt.h" "$Q/target/i386/nvmm/"
cd "$Q/target/i386/nvmm"
grep -q "nvmm-pt.c" meson.build ||
    sed -i '' "s/  'nvmm-accel-ops.c',/  'nvmm-accel-ops.c',\n  'nvmm-pt.c',/" meson.build
if ! grep -q "nvmm_pt_machine" nvmm-all.c; then
    sed -i '' 's|#include "nvmm-accel-ops.h"|#include "nvmm-accel-ops.h"\n#include "nvmm-pt.h"|' nvmm-all.c
    awk '{print} /^get_nvmm_mach\(void\)$/ {f=1}
        f && /^}$/ {print "\nstruct nvmm_machine *\nnvmm_pt_machine(void)\n{\n    return get_nvmm_mach();\n}"; f=0}' \
        nvmm-all.c > nvmm-all.c.new
    mv nvmm-all.c.new nvmm-all.c
fi
grep -q "nvmm_pt_machine" nvmm-all.c
