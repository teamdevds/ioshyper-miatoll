import os, sys
# usage: hook_arm_init.py [XNU_SRC] (default $XNU_SRC): deep_idle=2 needs this after kernel/assemble.sh
f = os.path.join(sys.argv[1] if len(sys.argv) > 1 else os.environ["XNU_SRC"], "osfmk/arm/arm_init.c")
t = open(f).read()
start = t.index("arm_init_idle_cpu(\n\tcpu_data_t      *cpu_data_ptr)")
old = "\tfiq_context_init(FALSE);\n\n\tcpu_idle_exit(TRUE);"
i = t.find(old, start)
if i < 0:
    old = "\tfiq_context_init(FALSE);\n\tcpu_idle_exit(TRUE);"
    i = t.find(old, start)
assert i > 0 and "psci_smp_idle_resume" not in t
new = "#if defined(GENERIC_PSCI_SMP)\n\t{\n\t\textern void psci_smp_idle_resume(void);\n\n\t\t/* hakios (miatoll 2026-12-20): back from deep_idle=2's power-off: GIC CPU interface, timers */\n\t\tpsci_smp_idle_resume();\n\t}\n#endif\n" + old
t = t[:i] + new + t[i + len(old):]
open(f, "w").write(t); print("hooked")
