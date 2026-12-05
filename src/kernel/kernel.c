/**
 * @file kernel.c
 * @brief Main Kernel Entry Point
 *
 * This file contains the main entry point for the JexOS kernel.
 * It initializes core subsystems (memory, interrupts, drivers, filesystem)
 * and hands over control to the shell.
 */

#define pr_fmt(fmt) "[KERNEL] " fmt
#include "kernel/printk.h"

// Standard headers
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "config.h"
#include "gdt.h"
#include "idt.h"
#include "isr.h"
#include "irq.h"
#include "keyboard.h"
#include "shell.h"
#include "terminal.h"
#include "serial.h"
#include "multiboot.h"
#include "pmm.h"
#include "paging.h"
#include "ports.h"
#include "test_suite.h"
#include "kheap.h"
#include "fat12.h"
#include "timer.h"
#include "fs.h"
#include "task.h"
#include "klog.h"
#include "syscall.h"
#include "pci.h"
#include "rtl8139.h"
#include "net.h"
#include "kernel/kallsyms.h"
#include "init.h"
#include "kernel/lockdep.h"
#include "kernel/vsnprintf.h"
#include "devtmpfs.h"
#include "jexfs.h"
#include "smp.h"
#include "apic.h"
#include "boottime.h"
#ifdef JEXOS_GFX
#include "gfx.h"
#endif
#ifdef JEXOS_GFX_RUNTIME
#include "gfx_mode.h"
#endif

// Kernel stack for user mode transitions
uint32_t kernel_stack_top;

// Globals for initcall parameter passing (e.g. pmm_init needs mboot info)
uint32_t g_mboot_magic;
multiboot_info_t* g_mboot_info;

/**
 * @brief Display boot banner with version, build date, RAM, NIC, and FS info.
 */
static void print_banner(void)
{
    char buf[128];

    terminal_writestring("\n");
    /* Show CPU count (updated by smp_init) */
    char cpuinfo[64];
    snprintf(cpuinfo, sizeof(cpuinfo), "JexOS v0.8.0 \x97 i386 \x97 %d CPU%s\n",
             cpu_count, cpu_count > 1 ? "s" : "");
    terminal_writestring(cpuinfo);
    terminal_writestring("Build: " __DATE__ " " __TIME__ "\n");
    log_serial("JexOS v0.8.0\n");

    /* RAM size from Multiboot info (safe in protected mode) */
    uint32_t ram_kb = g_mboot_info->mem_lower + g_mboot_info->mem_upper;
    snprintf(buf, sizeof(buf), "RAM: %u KB\n", ram_kb);
    terminal_writestring(buf);

    /* Serial mirror of the banner facts; VGA stays as before */
    pr_serial("sys: RAM %u KB\n", ram_kb);

    /* RTL8139 MAC address — check if driver is initialized */
    if (rtl8139_is_initialized()) {
        uint8_t mac[6];
        rtl8139_get_mac(mac);
        terminal_writestring("NIC: RTL8139 (");
        for (int i = 0; i < 6; i++) {
            snprintf(buf, 3, "%02x", mac[i]);
            terminal_writestring(buf);
            if (i < 5)
                terminal_putchar(':');
        }
        terminal_writestring(")\n");

        pr_serial("sys: eth0 RTL8139 %02x:%02x:%02x:%02x:%02x:%02x ip %u.%u.%u.%u\n",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                  our_ip & 0xFF, (our_ip >> 8) & 0xFF,
                  (our_ip >> 16) & 0xFF, (our_ip >> 24) & 0xFF);
    }

    /* Report the mounted rootfs rather than an old constant: the image is
     * 64 MB now and usually backed by the disk, not a RAM module. */
    uint64_t fs_bytes = jexfs_root_bytes();
    int fs_source = jexfs_root_source();
    int fs_version = jexfs_version();
    const char *fs_name = fs_version == 3 ? "JexFS v3"
                        : fs_version == 2 ? "JexFS v2"
                        : "JexFS";
    const char *fs_backing = fs_source == JEXFS_ROOT_DISK ? "disk"
                           : fs_source == JEXFS_ROOT_MODULE ? "RAM module"
                           : "unmounted";

    if (fs_bytes >= 1024u * 1024u &&
        (fs_bytes & ((1024u * 1024u) - 1u)) == 0)
        snprintf(buf, sizeof(buf), "FS: %s, %u MB (%s)\n", fs_name,
                 (unsigned)(fs_bytes >> 20), fs_backing);
    else if (fs_bytes)
        snprintf(buf, sizeof(buf), "FS: %s, %u KB (%s)\n", fs_name,
                 (unsigned)(fs_bytes >> 10), fs_backing);
    else
        snprintf(buf, sizeof(buf), "FS: %s, unmounted\n", fs_name);
    terminal_writestring(buf);

    pr_serial("sys: fs %s %u KB (%s), shell starting\n", fs_name,
              (unsigned)(fs_bytes >> 10), fs_backing);
    terminal_writestring("\n");
}

/**
 * @brief Kernel Entry Point
 *
 * Called by the bootloader (boot.s).
 *
 * @param magic The Multiboot magic number (should be MULTIBOOT_MAGIC_VALID).
 * @param mboot_info Pointer to the Multiboot information structure.
 */
void kernel_main(uint32_t magic, multiboot_info_t* mboot_info) {
	/* Anchor the boot-time measurement before any console setup. */
	boottime_start();

	/* VGA console first so later failures are visible */
	terminal_initialize();

    /* Serial log capture via QEMU -serial stdio */
    init_serial();
    klog_init();
    pr_info("JexOS Kernel Started\n");

    /* Store multiboot info globally for initcalls that need it (pmm_init) */
    g_mboot_magic = magic;
    g_mboot_info = mboot_info;

    /* Serial-only boot diagnostics (VGA output stays unchanged) */
    pr_serial("boot: multiboot magic=0x%08x flags=0x%08x\n",
              magic, mboot_info->flags);

    /* Initcalls in section order:
     *   early_initcalls:  CPU setup, interrupt controllers, memory management
     *   device_initcalls: drivers, filesystems, higher-level subsystems */
    initcalls_run();

#ifdef JEXOS_GFX
#if !defined(JEXOS_GFX_RUNTIME) && !defined(JEXOS_GFX_APPS)
    /* Paging is live after the early initcalls, so the LFB can be mapped.
     * The runtime and app flavors have no boot-time VBE block; they switch
     * later, per shell command. */
    if (gfx_init() < 0) {
        pr_err("graphics init failed\n");
#ifdef JEXOS_GFX_TEST
        outb(0xf4, 3);
        for (;;)
            __asm__ volatile("hlt");
#endif
    } else {
        int gfx_failures = gfx_selftest();
        if (gfx_failures)
            pr_err("graphics selftest failed: %d pixel(s)\n", gfx_failures);
#ifdef JEXOS_GFX_TEST
        /* Same isa-debug-exit protocol as the normal selftest flavor. */
        outb(0xf4, gfx_failures ? 3 : 0x10);
        for (;;)
            __asm__ volatile("hlt");
#endif
        /* The test flavor exits above, so only the shell flavor sees this. */
        gfx_console_init();
    }
#endif /* !JEXOS_GFX_RUNTIME && !JEXOS_GFX_APPS */
#endif

    lockdep_init();

    devtmpfs_init();
    fs_mount("/sys", "devtmpfs");

    pr_serial("mem: %u/%u MB used, %u KB free\n",
              pmm_get_used_memory() >> 20, pmm_get_total_memory() >> 20,
              pmm_get_free_memory() >> 10);

    /* CWD starts at root */
    cwd_inode = 1;

    /* SMP boot: scan ACPI, init APIC, wake APs. Runs before interrupts
     * are enabled and before the timer is initialized. */
    smp_init();

    /* Timer needs an explicit frequency; kept out of initcalls */
    pr_info("Initializing Timer...\n");
    init_timer(100);

    /* Calibrate the LAPIC timer against the now-running PIT, arm the
     * BSP's and signal the APs (waiting in their idle loops) to arm
     * theirs.  Preemption is per-CPU from here on. */
    init_lapic_timer();
    smp_timers_go();


    /* Kernel stack for the initial task */
    pr_info("Setup Stack...\n");
    void* kernel_stack = kmalloc(KERNEL_STACK_SIZE);
    kernel_stack_top = (uint32_t)kernel_stack + KERNEL_STACK_SIZE;

    /* Do NOT overwrite cur_task()->kstack here — it was already set to
     * the real kernel stack page by alloc_kernel_stack() in init_tasking().
     * Overwriting it with the heap address would make set_kernel_stack()
     * point TSS.esp0 at heap memory instead of the mapped stack page. */

    /* Enable interrupts globally (STI instruction) */
    __asm__ volatile("sti");

    /* First boot line proving the clock actually runs at 100 Hz. */
    timer_selftest();

    /* The PIT is live now, so the boot-time flavor can price the TSC. */
    boottime_calibrate();

    /* Sampled late enough that every AP has spun out of its park loop
     * and armed its own timer -- an immediate read raced them. */
    int online_cpus = 0;
    for (int i = 0; i < cpu_count; i++)
        if (cpus[i].online || cpus[i].is_bsp)
            online_cpus++;
    pr_serial("smp: %d/%d CPUs online, lapic timers armed=%d\n",
              online_cpus, cpu_count, lapic_timer_armed_count());

    pr_serial("task: pid %d on cpu%d, kstack top 0x%08x\n",
              cur_task() ? cur_task()->id : 0, cpu_id(), kernel_stack_top);

    /* Pick the rootfs: a JexFS on the disk if there is one, otherwise the
     * GRUB module.  Sleeps on the IDE mutex, so it must run here, not in
     * an initcall, and before the selftest suite or shell touch JexFS. */
    jexfs_mount_persistence();

#ifdef JEXOS_SELFTEST
    /* Trap any write to irq_routines[0] as a #DB panic: that word is dead
     * after IRQ registration, and the silent BSS wipe crosses it. */
    debug_arm_bss_watchpoint();
    pr_info("SELFTEST build: running full kernel self-test suite\n");
    {
        int failures = run_selftests();
        pr_serial("selftest: done, failures=%d\n", failures);
        /*
         * isa-debug-exit protocol: a byte written to port 0xf4 makes
         * QEMU exit with code (value << 1) | 1.
         * Pass uses 0x10 -> exit 33, deliberately far from QEMU's own
         * argument-error exit of 1 so an early crash can never look
         * like a green run.  Failures use 3 -> exit 7.
         */
        outb(0xf4, failures ? 3 : 0x10);
        for (;;)
            __asm__ volatile("hlt");
    }
#endif

#ifdef JEXOS_GFX_RUNTIME
    /* Test-only phase-2 round trip.  Errors stay on serial; the text shell
     * still starts so a failed VBE switch cannot strand the machine. */
    if (gfx_runtime_selftest() < 0)
        pr_err("runtime graphics round trip failed\n");
#endif

    pr_info("Starting Shell...\n");

    print_banner();
    shell_main();

    /* Not reached unless the shell exits */
    pr_info("Kernel Halted.\n");
    while(1) { __asm__ volatile("hlt"); }
}
