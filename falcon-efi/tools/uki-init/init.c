/* falcon-boot: the fixture UKI's /init (docs/DESIGN.md Sections 5.1 and 10).
 *
 * The smallest program that can answer one question: did the passphrase the
 * loader typed into a synthetic filesystem
 * arrive in the initramfs as a systemd credential? sd-stub packs the
 * `.cred` files it finds in the `<uki>.efi.extra.d` directory next to the
 * image into a cpio and merges that into the initrd, so by the time PID 1
 * runs the files are simply
 * sitting in /.extra/credentials/. This prints what is there and compares the
 * one we care about against a baked-in expected value.
 *
 * It is NOT systemd and does not pretend to be. A real initramfs would have
 * systemd's PID 1 import that directory (dropping the .cred suffix) and
 * systemd-cryptsetup consume `cryptsetup.passphrase` from it; what this
 * fixture proves is the link before that, which is the only link this repo
 * writes any code for. The naming that the later links require is recorded in
 * falcon-efi/src/pos/pos.c.
 *
 * THIS IS RIG SCAFFOLDING. The passphrase it knows is the well-known test one
 * from falcon-efi/tools/mk-test-stick.sh, and printing credential bytes is the
 * whole point of it. Nothing here belongs anywhere near a real initramfs.
 *
 * Built static by falcon-efi/tools/mk-test-uki.sh: it is PID 1 in an initramfs
 * with no libraries in it.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(__x86_64__)
#include <cpuid.h>
#include <x86intrin.h>
#endif

/* Must match FALCON_TEST_PASS in falcon-efi/tools/mk-test-stick.sh. */
#define EXPECT_PASS "falcon-test"

/* The name the whole chain turns on; see falcon-efi/src/pos/pos.c for why it is
 * this and not something readable. */
#define CRED_NAME "cryptsetup.passphrase.cred"

#define CRED_DIR "/.extra/credentials"

/* Enough for the fixture's credential many times over. A credential that does
 * not fit is reported as a mismatch, which is the answer we want from a
 * passphrase that is not the one we sent. */
#define READ_MAX 4096

/* The kernel gives an initramfs no console of its own: CONFIG_DEVTMPFS_MOUNT
 * explicitly does not apply here, so /dev is empty until we mount it. Without
 * this every print below goes to a closed descriptor and the run looks like a
 * hang. */
/* Everything the fixture proves is asserted by grepping the rig's serial
 * log, while a human doing UAT watches the QEMU window. The cmdline puts
 * tty0 last, so /dev/console (fd 1 below) is the screen; g_serial carries
 * the same bytes to ttyS0 (ttyAMA0 on AArch64) so the headless assertions
 * keep working. */
static int g_serial = -1;

static void open_console(void)
{
    int fd;

    (void)mkdir("/dev", 0755);
    (void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

    fd = open("/dev/console", O_RDWR);
    if (fd >= 0) {
        (void)dup2(fd, 0);
        (void)dup2(fd, 1);
        (void)dup2(fd, 2);
        if (fd > 2)
            (void)close(fd);
        setvbuf(stdout, NULL, _IONBF, 0);
    }
#if defined(__aarch64__)
    /* The virt machine's serial port is a PL011. */
    g_serial = open("/dev/ttyAMA0", O_WRONLY | O_NOCTTY);
#else
    g_serial = open("/dev/ttyS0", O_WRONLY | O_NOCTTY);
#endif
}

/* printf to both the console and the serial log; every line the fixture
 * emits goes through here so the two audiences cannot diverge. */
static void outf(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof line)
        n = (int)(sizeof line) - 1;
    /* glibc marks write() warn_unused_result; a fixture print that fails
     * has nowhere to report to, so the results are consumed explicitly. */
    if (write(1, line, (size_t)n) < 0) { /* nothing to do */ }
    if (g_serial >= 0 && write(g_serial, line, (size_t)n) < 0) {
        /* nothing to do */
    }
}

/* Prints the first `max` bytes of a credential with the unprintables escaped.
 * The fixture passphrase is not a secret, and seeing the exact bytes is how a
 * stray newline or a NUL terminator gets caught rather than guessed at. */
static void format_bytes(const unsigned char *p, size_t n, char *out,
                         size_t cap)
{
    size_t i;
    size_t w = 0;

    for (i = 0; i < n && w + 5 < cap; i++) {
        if (p[i] >= 0x20 && p[i] < 0x7f) {
            out[w++] = (char)p[i];
        } else {
            w += (size_t)snprintf(out + w, cap - w, "\\x%02x", p[i]);
        }
    }
    out[w] = '\0';
}

static ssize_t read_file(const char *path, unsigned char *buf, size_t cap)
{
    ssize_t total = 0;
    int fd = open(path, O_RDONLY);

    if (fd < 0)
        return -1;
    for (;;) {
        ssize_t n = read(fd, buf + total, cap - (size_t)total);

        if (n < 0) {
            (void)close(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += n;
        if ((size_t)total >= cap)
            break;
    }
    (void)close(fd);
    return total;
}

/* ---- the boot-timing variables (DESIGN Section 5.5) ----
 *
 * What systemd-analyze would read: each variable as efivarfs shows it, a
 * 4-byte attribute word and the value, which the loader writes as UTF-16
 * with its terminator. Printed as FALCON-BLI-VAR lines for the rig to
 * judge against the loader's own serial line. Beside them, the kernel's
 * TSC rate from its log and the counter now in microseconds at that rate:
 * a clock the loader had no hand in, for the rig to hold the loader's
 * timestamps and rate against; and whether a hypervisor is present. */

#define LOADER_GUID "4a67b082-0a4c-41cf-b6c7-440b29bb8c4f"
#define FALCON_GUID "50614485-081b-4b7c-8b54-2abeffdf2fb3"
#define EFIVARS "/sys/firmware/efi/efivars"

/* Debian builds efivarfs as a module, which mk-test-uki.sh stages as
 * /efivarfs.ko; a kernel with it built in comes with no file. */
static void efivarfs_load(void)
{
    int fd = open("/efivarfs.ko", O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        return;
    if (syscall(SYS_finit_module, fd, "", 0) != 0)
        outf("FALCON-BLI-EFIVARFS module refused\n");
    (void)close(fd);
}

static void bli_var(const char *name, const char *guid)
{
    unsigned char buf[512];
    char path[256];
    char val[256];
    ssize_t n;
    size_t i, w = 0;
    unsigned attrs;
    int nul = 0;

    snprintf(path, sizeof path, EFIVARS "/%s-%s", name, guid);
    n = read_file(path, buf, sizeof buf);
    if (n < 4) {
        outf("FALCON-BLI-VAR %s missing\n", name);
        return;
    }
    attrs = (unsigned)buf[0] | (unsigned)buf[1] << 8 |
            (unsigned)buf[2] << 16 | (unsigned)buf[3] << 24;
    for (i = 4; i + 1 < (size_t)n && w + 1 < sizeof val; i += 2) {
        unsigned u = (unsigned)buf[i] | (unsigned)buf[i + 1] << 8;

        if (u == 0) {
            nul = i + 2 == (size_t)n;
            break;
        }
        val[w++] = u >= 0x20 && u < 0x7f ? (char)u : '?';
    }
    val[w] = '\0';
    outf("FALCON-BLI-VAR %s attrs=0x%x nul=%d value=%s\n", name, attrs, nul,
         val);
}

/* The kernel's TSC rate in kHz, from the last "tsc: Detected" or "tsc:
 * Refined TSC clocksource calibration:" line in its log; 0 if neither. */
#if defined(__x86_64__)

static unsigned long kernel_tsc_khz(void)
{
    static char log[1 << 20];
    unsigned long khz = 0;
    char *p;
    int n = klogctl(3, log, (int)sizeof log - 1);

    if (n <= 0)
        return 0;
    log[n] = '\0';
    for (p = log; (p = strstr(p, "tsc: ")) != NULL; p++) {
        const char *q = NULL;

        if (strncmp(p, "tsc: Detected ", 14) == 0)
            q = p + 14;
        else if (strncmp(p, "tsc: Refined TSC clocksource calibration: ",
                         42) == 0)
            q = p + 42;
        if (q != NULL) {
            double mhz = strtod(q, NULL);

            if (mhz > 0)
                khz = (unsigned long)(mhz * 1000.0 + 0.5);
        }
    }
    return khz;
}

/* CPUID.1:ECX bit 31, as the loader's APERF/MPERF guard reads it
 * (falcon-efi/src/tsc/tsc.c): 1 under a hypervisor, where FalconKdfInfo
 * must name no clock. */
static unsigned hypervisor(void)
{
    unsigned a, b, c, d;

    if (__get_cpuid(1u, &a, &b, &c, &d) == 0)
        return 0;
    return (c >> 31) & 1u;
}

static unsigned long long counter(void)
{
    return (unsigned long long)__rdtsc();
}

#elif defined(__aarch64__)

/* The generic timer the AArch64 loader counts on (falcon-efi/src/tsc), at
 * the rate the firmware set; Linux lets user space read both. */
static unsigned long kernel_tsc_khz(void)
{
    unsigned long long f;

    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return (unsigned long)(f / 1000u);
}

/* No effective clock on AArch64, so nothing to name. */
static unsigned hypervisor(void)
{
    return 0;
}

static unsigned long long counter(void)
{
    unsigned long long v;

    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v) : : "memory");
    return v;
}

#endif

static void bli_report(void)
{
    static const char *const loader[] = {
        "LoaderTimeInitUSec", "LoaderTimeExecUSec", "LoaderInfo",
        "LoaderFirmwareInfo", "LoaderFirmwareType",
    };
    unsigned long khz;
    size_t i;

    (void)mkdir("/sys", 0755);
    (void)mount("sysfs", "/sys", "sysfs", 0, NULL);
    efivarfs_load();
    if (mount("efivarfs", EFIVARS, "efivarfs", MS_RDONLY, NULL) != 0)
        outf("FALCON-BLI-EFIVARFS unavailable\n");
    for (i = 0; i < sizeof loader / sizeof loader[0]; i++)
        bli_var(loader[i], LOADER_GUID);
    bli_var("FalconTimeWaitUSec", FALCON_GUID);
    bli_var("FalconTimeKdfUSec", FALCON_GUID);
    bli_var("FalconKdfInfo", FALCON_GUID);
    bli_var("FalconReadInfo", FALCON_GUID);

    /* Read after the variables, so it is later than all of them. */
    khz = kernel_tsc_khz();
    if (khz != 0) {
        unsigned __int128 t = counter();

        outf("FALCON-BLI-KERNEL tsc_khz=%lu now_usec=%llu hypervisor=%u\n",
             khz, (unsigned long long)(t * 1000u / khz), hypervisor());
    } else {
        outf("FALCON-BLI-KERNEL tsc_khz=0 hypervisor=%u\n", hypervisor());
    }
}

/* What describes this machine to the kernel: a devicetree (U-Boot, many
 * boards) or ACPI (OVMF, AAVMF, PCs). The firmware's choice reaches the
 * kernel through the EFI configuration table with nothing in between, so the
 * rig checks that it arrived. Read after bli_report mounted sysfs. */
static void firmware_report(void)
{
    struct stat st;
    int dt = stat("/sys/firmware/devicetree/base", &st) == 0;
    int acpi = stat("/sys/firmware/acpi/tables", &st) == 0;

    outf("FALCON-UKI-FIRMWARE %s\n",
         dt && !acpi ? "devicetree" : acpi && !dt ? "acpi" :
         dt ? "devicetree+acpi" : "neither");
}

/* The processors the kernel brought up, as sysfs lists them ("0-3"). A
 * loader that started the others for its keyslots (falcon-efi/src/mp,
 * falcon-bios/src/mp) has to hand them back where the kernel can start
 * them again; one it left running its own code, or halted where INIT
 * cannot reach, is missing here. Read after bli_report mounted sysfs. */
static void cpus_report(void)
{
    unsigned char buf[64];
    ssize_t n = read_file("/sys/devices/system/cpu/online", buf,
                          sizeof buf - 1u);

    if (n <= 0) {
        outf("FALCON-UKI-CPUS unknown\n");
        return;
    }
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
        n--;
    buf[n] = 0;
    outf("FALCON-UKI-CPUS %s\n", (const char *)buf);
}

int main(void)
{
    unsigned char buf[READ_MAX];
    char path[512];
    DIR *d;
    struct dirent *e;
    int found = 0;
    int matched = 0;

    open_console();

    outf("\nFALCON-UKI-INIT\n");

    d = opendir(CRED_DIR);
    if (!d) {
        outf("FALCON-CRED-DIR-MISSING %s\n", CRED_DIR);
    } else {
        while ((e = readdir(d)) != NULL) {
            struct stat st;
            ssize_t n;

            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            found++;
            snprintf(path, sizeof path, "%s/%s", CRED_DIR, e->d_name);
            if (stat(path, &st) != 0)
                st.st_size = -1;
            outf("FALCON-CRED-FILE %s %lld bytes\n", e->d_name,
                 (long long)st.st_size);

            n = read_file(path, buf, sizeof buf);
            if (n < 0) {
                outf("FALCON-CRED-UNREADABLE %s\n", e->d_name);
                continue;
            }
            {
                char shown[512];

                format_bytes(buf, (size_t)n < 64 ? (size_t)n : 64,
                             shown, sizeof shown);
                outf("FALCON-CRED-HEAD %s [%s]\n", e->d_name, shown);
            }

            if (strcmp(e->d_name, CRED_NAME) == 0 &&
                (size_t)n == strlen(EXPECT_PASS) &&
                memcmp(buf, EXPECT_PASS, (size_t)n) == 0)
                matched = 1;
        }
        (void)closedir(d);
        outf("FALCON-CRED-COUNT %d\n", found);
    }

    if (matched)
        outf("FALCON-CRED-OK\n");
    else
        outf("FALCON-CRED-FAIL\n");

    bli_report();
    cpus_report();
    firmware_report();

    outf("FALCON-UKI-DONE\n");
    /* A human watching the QEMU window needs a moment to read the result;
     * a headless run just costs six extra seconds. Announced so the pause
     * reads as deliberate rather than a hang. */
    outf("powering off in 6 seconds.\n");
    (void)fflush(stdout);
    sleep(6);
    sync();
    /* Powering off rather than halting so the rig's QEMU exits on its own and
     * a headless run does not need a timeout to end. */
    (void)reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
