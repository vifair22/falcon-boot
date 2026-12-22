/* falcon-boot mkstick: `create`, the whole device-configuration flow of
 * DESIGN Section 8.
 *
 * What this command is. It turns a blank block device or image file into the
 * four-partition stick of DESIGN Section 3, with the Secure Boot chain of
 * Section 4 on p1, a MOK keypair whose private half lands only inside p3's
 * LUKS volume per Section 7.5, and whatever UKIs the user named signed with
 * that key and staged on p3.
 *
 * What it is not. It signs, it never verifies-and-permits: enforcement is the
 * platform's (Section 7.2), and nothing here can relax it. The loader it
 * installs is signed here, in userland, because the loader itself never holds
 * a key.
 *
 * The order of the steps is load-bearing in two places and arbitrary
 * everywhere else:
 *
 *   - The partition table is written before anything is attached, because
 *     losetup -P is what publishes the partition nodes and it reads the table
 *     it finds at attach time.
 *   - The MOK keypair exists before the loader is signed, which is before p1
 *     is populated, because the name our loader takes on p1 is read out of
 *     the shim binary and the file we copy there has to be the signed one.
 *
 * Resource discipline: every loop device, mapper and mount is registered with
 * cleanup.h the instant it exists and released in reverse order, so that an
 * error return and a Ctrl-C leave the same (clean) machine state.
 */

#include <mkstick/mkstick.h>

#include <ctype.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <common/datadir.h>
#include <common/log.h>
#include <common/proc.h>
#include <common/util.h>
#include <mkstick/bioscore.h>
#include <mkstick/cleanup.h>
#include <mkstick/createui.h>
#include <mkstick/disk.h>
#include <mkstick/drives.h>
#include <mkstick/keys.h>
#include <mkstick/pass.h>
#include <mkstick/records.h>
#include <mkstick/shimname.h>

#include <fs/fs.h>
#include <ident/ident.h>
#include <media/extmap.h>
#include <part/part.h>
#include <part/table.h>

/* Where stage 3 and the marker go in p1's reserved sectors: the numbers the
 * boot record carries (DESIGN Section 3.3). */
#include <falcon-bios/src/start/biosdefs.h>

#define DEFAULT_SHIM_DIR   FALCON_DATADIR "/shim/bins"
#define DEFAULT_LOADER     FALCON_DATADIR "/bin/falcon-boot.efi"
#define DEFAULT_LOADER_AA64 FALCON_DATADIR "/bin/falcon-boot-aa64.efi"
/* The signing appliance (DESIGN Section 7.5), unsigned, as the release
 * ships it and `make appliance` builds it. */
#define DEFAULT_APPLIANCE      FALCON_DATADIR "/appliance/appliance-uki.efi"
#define DEFAULT_APPLIANCE_AA64 FALCON_DATADIR "/appliance/appliance-uki-aa64.efi"
#define DEFAULT_STAGE3     FALCON_DATADIR "/bin/falcon-bios-stage3.bin"

/* Every external tool this command needs, checked before the first byte is
 * written. Discovering that mkfs.exfat is missing after p1 has been formatted
 * would leave a half-built stick for no reason. */
static const char *const required_tools[] = {
    "sgdisk", "mkfs.fat", "mkfs.exfat", "mkfs.ext4",
    "cryptsetup", "losetup", "mount", "umount", "openssl", "sbsign"
};

static const cli_opt create_opts[] = {
    { "force", CLI_OPT_FLAG, 0, NULL,
      "required for a block device; also overwrites an existing stick" },
    { "size", CLI_OPT_VALUE, 0, "<size>",
      "create the image file at this size when it does not exist" },
    { "p1-size", CLI_OPT_VALUE, 0, "<size>",
      "ESP size (default 64M)" },
    { "iso-size", CLI_OPT_VALUE, 0, "<size|rest>",
      "p2, the exFAT ISO library (default: half of what is left)" },
    { "p3-size", CLI_OPT_VALUE, 0, "<size>",
      "p3, the LUKS2 UKI shelf (default 1G)" },
    { "p4-size", CLI_OPT_VALUE, 0, "<size|rest>",
      "p4, LUKS2 root and home (default: the rest)" },
    { "passphrase-file", CLI_OPT_VALUE, 0, "<file>",
      "read the p3/p4 passphrase from this file instead of prompting" },
    { "shim", CLI_OPT_VALUE, 0, "<dir>",
      "directory holding shimx64.efi, shimaa64.efi and their MokManagers" },
    { "loader", CLI_OPT_VALUE, 0, "<file>",
      "the falcon-boot.efi to sign and install" },
    { "loader-aa64", CLI_OPT_VALUE, 0, "<file>",
      "the AArch64 falcon-boot-aa64.efi (default " DEFAULT_LOADER_AA64 ")" },
    { "no-aa64", CLI_OPT_FLAG, 0, NULL,
      "no AArch64 loader: the stick boots x86-64 machines only" },
    { "uki", CLI_OPT_VALUE, 1, "<file>",
      "a UKI to sign with the MOK and stage on p3:/uki" },
    { "appliance", CLI_OPT_VALUE, 0, "<file>",
      "the signing appliance UKI for p3 (default " DEFAULT_APPLIANCE ")" },
    { "appliance-aa64", CLI_OPT_VALUE, 0, "<file>",
      "the AArch64 appliance (default " DEFAULT_APPLIANCE_AA64 ")" },
    { "no-appliance", CLI_OPT_FLAG, 0, NULL,
      "stage no signing appliance on p3" },
    { "cn", CLI_OPT_VALUE, 0, "<name>",
      "subject CN of the MOK certificate" },
    { "key", CLI_OPT_VALUE, 0, "<file>",
      "an existing MOK private key (PEM) instead of a new one" },
    { "cert", CLI_OPT_VALUE, 0, "<file>",
      "its certificate (PEM), with --key" },
    { "cert-out", CLI_OPT_VALUE, 0, "<file>",
      "also write the PUBLIC certificate here, in PEM form" },
    { "key-out", CLI_OPT_VALUE, 0, "<dir>",
      "also keep the MOK key and cert here (host-side signing route)" },
    { "no-p4", CLI_OPT_FLAG, 0, NULL,
      "no p4: a shelf for UKIs and blessing, no personal-OS root" },
    { "no-p3", CLI_OPT_FLAG, 0, NULL,
      "no p3 and no p4: an ISO stick; the MOK key lives in --key-out" },
    { "p3-plain", CLI_OPT_FLAG, 0, NULL,
      "create p3 WITHOUT LUKS; no on-stick private key, no signing appliance" },
    { "p2-fs", CLI_OPT_VALUE, 0, "<fs>",
      "filesystem for p2 (default exfat)" },
    { "p3-fs", CLI_OPT_VALUE, 0, "<fs>",
      "filesystem for p3 (default ext4)" },
    { "stage3", CLI_OPT_VALUE, 0, "<file>",
      "the BIOS stage 3 p1's reserved sectors are sized for (default "
      DEFAULT_STAGE3 ")" }
};

/* ---- filesystem choices (DESIGN Section 8) ----
 *
 * Per role, because the roles are not interchangeable. p2 must be readable
 * by every desktop OS the user drags an ISO from, and by WinPE, and must
 * resolve a file to its extents for the injection framework (DESIGN
 * Section 6.2). p3 is read by our driver alone.
 *
 * Each list is cross-checked against the loader's own registry, so this
 * tool cannot offer to create something the loader could not then mount. */
static const char *const p2_implemented[] = { "exfat", "fat32" };
static const char *const p3_implemented[] = { "ext4", "fat32", "btrfs",
                                               "xfs" };

/* Every filesystem mkstick makes, so a name that is another partition's
 * choice is refused as that rather than as unknown. */
static const char *const sanctioned[] = {
    "exfat", "ext4", "fat32", "xfs", "btrfs"
};

/* The program that makes a choice, for the PATH check before anything is
 * written; mkfs.fat and mkfs.exfat are on the required list already. */
static const char *mkfs_tool(const char *fs)
{
    if (strcmp(fs, "btrfs") == 0)
        return "mkfs.btrfs";
    if (strcmp(fs, "xfs") == 0)
        return "mkfs.xfs";
    return NULL;
}

/* The name a choice goes by in the loader's registry. mkstick says fat32
 * because that is the FAT it makes; the driver reads FAT12/16/32 and is
 * registered as "fat". */
static const char *registry_name(const char *fs)
{
    return strcmp(fs, "fat32") == 0 ? "fat" : fs;
}

static int in_list(const char *const *list, size_t n, const char *name)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (strcmp(list[i], name) == 0)
            return 1;
    }
    return 0;
}

static cli_status fs_choose(const cli_args *a, const char *opt,
                            const char *const *impl, size_t n,
                            const char *dflt, const char **out)
{
    const char *want = cli_value(a, opt, dflt);
    char names[64];
    size_t used = 0;
    size_t i;

    *out = dflt;
    if (in_list(impl, n, want)) {
        /* The loader's registry is the authority on "implemented": if these
         * two ever disagree, the stick is the thing that would not boot. */
        if (fs_by_name(registry_name(want)) == NULL)
            return set_error(CLI_ERR_INTERNAL,
                             "%s is listed here but no loader driver claims "
                             "that name", want);
        *out = want;
        return CLI_OK;
    }
    names[0] = '\0';
    for (i = 0; i < n; i++) {
        int w = snprintf(names + used, sizeof names - used, "%s%s",
                         i == 0 ? "" : ", ", impl[i]);

        if (w < 0 || (size_t)w >= sizeof names - used)
            break;
        used += (size_t)w;
    }
    if (in_list(sanctioned, sizeof sanctioned / sizeof sanctioned[0], want))
        return set_error(CLI_ERR_USAGE,
                         "--%s %s: not a filesystem for this partition; "
                         "it takes %s", opt, want, names);
    return set_error(CLI_ERR_USAGE,
                     "--%s %s: no such filesystem; this partition takes %s",
                     opt, want, names);
}

/* What `create` was asked to build, beyond the sizes. Gathered once so the
 * steps below take a decision rather than re-reading the command line. */
typedef struct {
    int         has_p3;
    int         has_p4;
    int         p3_plain;
    const char *p2_fs;
    const char *p3_fs;
} fs_plan;

static unsigned n_parts(const fs_plan *p)
{
    return p->has_p4 ? 4u : p->has_p3 ? 3u : 2u;
}

/* ---- a small argv builder, because sgdisk's arguments are computed ---- */

#define AB_MAX_ARGS 64u
#define AB_MAX_POOL 32u
#define AB_POOL_LEN 128u

typedef struct {
    const char *argv[AB_MAX_ARGS];
    size_t      n;
    char        pool[AB_MAX_POOL][AB_POOL_LEN];
    size_t      npool;
    cli_status  rc;
} argbuf;

static void ab_add(argbuf *a, const char *s)
{
    if (a->rc != CLI_OK)
        return;
    if (a->n + 1u >= AB_MAX_ARGS) {
        a->rc = set_error(CLI_ERR_INTERNAL, "argv overflow building a command");
        return;
    }
    a->argv[a->n++] = s;
    a->argv[a->n] = NULL;
}

static void ab_addf(argbuf *a, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void ab_addf(argbuf *a, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (a->rc != CLI_OK)
        return;
    if (a->npool >= AB_MAX_POOL) {
        a->rc = set_error(CLI_ERR_INTERNAL, "argument pool exhausted");
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(a->pool[a->npool], AB_POOL_LEN, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= AB_POOL_LEN) {
        a->rc = set_error(CLI_ERR_RANGE, "argument too long");
        return;
    }
    ab_add(a, a->pool[a->npool]);
    a->npool++;
}

/* ---- sizing (DESIGN Section 3: p1 ~64 MB, p3 ~1 GB, p2 and p4 bulk) ---- */

typedef struct {
    uint64_t size[MKS_PARTS];   /* bytes, each a multiple of MKS_ALIGN */
} layout;

static uint64_t round_down(uint64_t v, uint64_t to)
{
    return v - (v % to);
}

/* One size option: an absolute size, or the word "rest". `rest` is reported
 * through *is_rest so the caller can decide what "the rest" means; only p2
 * and p4 accept it, because only they have a remainder to take. */
static cli_status size_opt(const cli_args *a, const char *name,
                           uint64_t dflt, uint64_t *out, int *is_rest)
{
    const char *text = cli_value(a, name, NULL);
    cli_status rc;

    if (is_rest != NULL)
        *is_rest = 0;
    if (text == NULL) {
        *out = dflt;
        return CLI_OK;
    }
    if (strcmp(text, "rest") == 0) {
        if (is_rest == NULL)
            return set_error(CLI_ERR_USAGE,
                             "--%s cannot be 'rest'; only --iso-size and "
                             "--p4-size split the remainder", name);
        *is_rest = 1;
        *out = 0;
        return CLI_OK;
    }
    rc = util_parse_size(text, out);
    if (rc != CLI_OK)
        return rc;
    *out = round_down(*out, MKS_ALIGN);
    return CLI_OK;
}

/* An absent partition is size 0 and has no floor; p2 takes what p4 would
 * have, unless --iso-size pins it. */
static cli_status plan_layout(const cli_args *a, uint64_t disk_bytes,
                              const fs_plan *parts, layout *out)
{
    /* One MiB at the front for the protective MBR and the primary GPT (which
     * need 34 sectors) and one at the back for the backup GPT, both rounded
     * up to the alignment so every partition start is a whole number of 4 KiB
     * filesystem blocks. */
    const uint64_t overhead = 2u * (uint64_t)MKS_ALIGN;
    const uint64_t floor_[MKS_PARTS] = {
        MKS_MIN_P1, MKS_MIN_P2, MKS_MIN_P3, MKS_MIN_P4
    };
    static const char *const label[MKS_PARTS] = { "p1", "p2", "p3", "p4" };
    uint64_t pool;
    uint64_t p1 = 0;
    uint64_t p2 = 0;
    uint64_t p3 = 0;
    uint64_t p4 = 0;
    int p2_rest = 0;
    int p4_rest = 0;
    int p2_takes_rest;
    int p4_takes_rest;
    uint64_t rest;
    cli_status rc;
    size_t i;

    if (disk_bytes <= overhead)
        return set_error(CLI_ERR_RANGE, "target is only %llu bytes",
                         (unsigned long long)disk_bytes);
    pool = round_down(disk_bytes - overhead, MKS_ALIGN);

    rc = size_opt(a, "p1-size", MKS_DEFAULT_P1, &p1, NULL);
    if (rc != CLI_OK)
        return rc;
    rc = size_opt(a, "p3-size", parts->has_p3 ? MKS_DEFAULT_P3 : 0, &p3, NULL);
    if (rc != CLI_OK)
        return rc;
    rc = size_opt(a, "iso-size", 0, &p2, &p2_rest);
    if (rc != CLI_OK)
        return rc;
    rc = size_opt(a, "p4-size", 0, &p4, &p4_rest);
    if (rc != CLI_OK)
        return rc;
    if (!parts->has_p4 && !p2_rest && p2 == 0)
        p2_rest = 1;

    if (p1 + p3 + MKS_MIN_P2 + (parts->has_p4 ? MKS_MIN_P4 : 0) > pool)
        return set_error(CLI_ERR_RANGE,
                         "the target holds %llu bytes, which does not cover "
                         "p1 (%llu) + p3 (%llu) and the floors for p2 and p4; "
                         "shrink --p1-size/--p3-size or use a larger target",
                         (unsigned long long)pool, (unsigned long long)p1,
                         (unsigned long long)p3);
    rest = pool - p1 - p3;

    /* The split rule, stated once: an explicit size wins; one explicit size
     * leaves the whole remainder to the other; with neither given the
     * remainder is halved, because a stick is equally an ISO library and a
     * personal OS and guessing either way would be wrong half the time. Two
     * explicit sizes are taken literally, free space and all. */
    if (p2_rest && p4_rest)
        return set_error(CLI_ERR_USAGE,
                         "--iso-size and --p4-size cannot both be 'rest'");

    /* "Takes the rest" is either asked for by name or implied by the other
     * one having been pinned. Deciding it up front keeps the chain below to
     * three distinct outcomes instead of five branches with repeated bodies. */
    p2_takes_rest = p2_rest || (!p4_rest && p2 == 0 && p4 != 0);
    p4_takes_rest = p4_rest || (!p2_rest && p4 == 0 && p2 != 0);

    if (!p2_rest && !p4_rest && p2 == 0 && p4 == 0) {
        p2 = round_down(rest / 2u, MKS_ALIGN);
        p4 = rest - p2;
    } else if (p2_takes_rest)
        p2 = (rest > p4) ? rest - p4 : 0;
    else if (p4_takes_rest)
        p4 = (rest > p2) ? rest - p2 : 0;

    if (p2 + p4 > rest)
        return set_error(CLI_ERR_RANGE,
                         "p2 (%llu) and p4 (%llu) do not fit in the %llu "
                         "bytes left after p1 and p3",
                         (unsigned long long)p2, (unsigned long long)p4,
                         (unsigned long long)rest);

    out->size[0] = p1;
    out->size[1] = p2;
    out->size[2] = p3;
    out->size[3] = parts->has_p4 ? p4 : 0;

    for (i = 0; i < MKS_PARTS; i++) {
        if ((i == 2 && !parts->has_p3) || (i == 3 && !parts->has_p4))
            continue;
        if (out->size[i] < floor_[i]) {
            char want[32];
            char got[32];

            return set_error(CLI_ERR_RANGE,
                             "%s would be %s, below the %s it needs to hold "
                             "what DESIGN Section 3 puts there",
                             label[i],
                             util_format_size(out->size[i], got, sizeof got),
                             util_format_size(floor_[i], want, sizeof want));
        }
        if (out->size[i] % MKS_ALIGN != 0)
            return set_error(CLI_ERR_INTERNAL, "%s is not aligned", label[i]);
    }
    return CLI_OK;
}

/* ---- shim discovery ---- */

/* ---- the target ---- */

static cli_status ensure_target(const cli_args *a, mks_disk *d,
                                const char *path)
{
    const char *size_text = cli_value(a, "size", NULL);
    cli_status rc;

    if (!util_is_file(path) && !util_is_block(path)) {
        uint64_t want;
        int fd;

        if (size_text == NULL)
            return set_error(CLI_ERR_NOTFOUND,
                             "%s does not exist; pass --size to create an "
                             "image file of that size", path);
        rc = util_parse_size(size_text, &want);
        if (rc != CLI_OK)
            return rc;

        fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0)
            return set_error_errno(CLI_ERR_IO, "creating %s", path);
        if (ftruncate(fd, (off_t)want) != 0) {
            (void)close(fd);
            return set_error_errno(CLI_ERR_IO, "sizing %s", path);
        }
        (void)close(fd);
        log_info("created %s", path);
    } else if (size_text != NULL) {
        log_warn("--size is ignored: %s already exists", path);
    }

    return disk_stat(d, path);
}

/* The idempotence guard. A target that already carries a partition table,
 * MBR or GPT, is almost always the user running the same command twice (the
 * second run would destroy the stick they just built, including the only
 * copy of its MOK private key) or the wrong disk: an MBR Windows disk is not
 * an empty one (DESIGN Section 3.2). --force is the way to say it was meant. */
static cli_status refuse_existing(const mks_disk *d, int force)
{
    static mks_records recs;
    char what[160];
    char idhex[33];
    int falcon;
    cli_status rc;

    rc = records_read(&recs, d->path, d->sector, d->size);
    if (rc != CLI_OK)
        return rc;
    if (recs.rc == PART_ERR_NO_TABLE ||
        (recs.rc == PART_OK && recs.table.count == 0u))
        return CLI_OK;

    if (recs.rc != PART_OK) {
        (void)snprintf(what, sizeof what,
                       "a partition table that does not read cleanly "
                       "(part_read_table %d)", recs.rc);
    } else {
        (void)snprintf(what, sizeof what, "%s table with %u partition(s)",
                       recs.table.id.kind == PART_KIND_GPT ? "a GPT" : "an MBR",
                       recs.table.count);
    }
    falcon = records_find(&recs, IDENT_ROLE_BOOT, 0);
    if (falcon < 0)
        falcon = records_find(&recs, IDENT_ROLE_SHELF, 0);
    if (falcon >= 0)
        records_id_hex(recs.recs[falcon].rec.install_id, idhex);

    if (force) {
        log_warn("%s already carries %s; --force given, overwriting",
                 d->path, what);
        return CLI_OK;
    }
    if (falcon >= 0)
        return set_error(CLI_ERR_EXISTS,
                         "%s already carries %s and is falcon install %s (its "
                         "p3 holds the only copy of that stick's MOK private "
                         "key); pass --force to overwrite it", d->path, what,
                         idhex);
    return set_error(CLI_ERR_EXISTS,
                     "%s already carries %s; pass --force to overwrite it",
                     d->path, what);
}

/* p1's reserved sectors hold stage 3 and the marker (DESIGN Section 3.3),
 * sized by bioscore_reserved_for from the stage 3 this build has: room for
 * twice it, at least 1 MiB. With no stage 3 built, the 1 MiB floor, which
 * is five times the stick's stage 3 today. */
static uint32_t p1_reserved(const char *stage3)
{
    struct stat st;
    size_t len = 0;

    if (stat(stage3, &st) == 0 && S_ISREG(st.st_mode))
        len = (size_t)st.st_size;
    else
        log_info("no %s; sizing p1's reserved sectors for the 1 MiB floor",
                 stage3);
    return bioscore_reserved_for(BOOTPART_STAGE3_SECTOR, len);
}

/* ---- the steps ---- */

static cli_status write_partition_table(const mks_disk *d, const layout *l,
                                        unsigned nparts)
{
    argbuf ab;
    uint64_t mib[MKS_PARTS];
    size_t i;

    for (i = 0; i < MKS_PARTS; i++)
        mib[i] = l->size[i] / ((uint64_t)1024 * 1024);

    memset(&ab, 0, sizeof ab);
    ab.rc = CLI_OK;
    ab_add(&ab, "sgdisk");
    ab_add(&ab, "--zap-all");

    /* p1 starts at the 1 MiB alignment boundary; every later partition takes
     * sgdisk's "0" for start, which means the next aligned free block. */
    ab_addf(&ab, "-n1:1M:+%lluM", (unsigned long long)mib[0]);
    ab_addf(&ab, "-t1:%s", MKS_TYPE_ESP);
    ab_addf(&ab, "-c1:%s", MKS_LABEL_P1);

    /* p2's -c is not a label for the user's benefit: with a type GUID the
     * whole world shares, the name is what tells the loader this partition is
     * ours (DESIGN Section 3, and the selfcheck in guid.c). */
    ab_addf(&ab, "-n2:0:+%lluM", (unsigned long long)mib[1]);
    ab_addf(&ab, "-t2:%s", MKS_TYPE_ISO);
    ab_addf(&ab, "-c2:%s", MKS_LABEL_P2);

    if (nparts >= 3u) {
        ab_addf(&ab, "-n3:0:+%lluM", (unsigned long long)mib[2]);
        ab_addf(&ab, "-t3:%s", MKS_TYPE_SHELF);
        ab_addf(&ab, "-c3:%s", MKS_LABEL_P3);
    }
    if (nparts >= 4u) {
        ab_addf(&ab, "-n4:0:+%lluM", (unsigned long long)mib[3]);
        ab_addf(&ab, "-t4:%s", MKS_TYPE_LUKS);
        ab_addf(&ab, "-c4:%s", MKS_LABEL_P4);
    }

    ab_add(&ab, d->path);
    if (ab.rc != CLI_OK)
        return ab.rc;

    log_info("partitioning (GPT, %u partitions per DESIGN Section 3)", nparts);
    {
        proc_spec spec;

        memset(&spec, 0, sizeof spec);
        spec.argv = ab.argv;
        spec.quiet_stdout = (cli_log_level_get() > CLI_LOG_DEBUG);
        return proc_run(&spec);
    }
}

/* ---- the identity records (DESIGN Section 3.1) ----
 *
 * One install ID for the stick, in every partition's record: p1's in its
 * boot sector (binary, and in FAT32's backup boot sector), p2's and a
 * plaintext p3's in /.falcon at their root, a LUKS2 p3's in a `falcon`
 * token in its header. p4 carries none: nothing of falcon's reads it. */

static void make_record(ident_rec *r, ident_role role,
                        const uint8_t id[IDENT_ID_LEN])
{
    memset(r, 0, sizeof *r);
    r->version = IDENT_VERSION;
    r->role = role;
    if (role == IDENT_ROLE_BOOT) {
        r->stage3_sector = BOOTPART_STAGE3_SECTOR;
        r->marker_sector = BOOTPART_MARKER_SECTOR;
    }
    memcpy(r->install_id, id, IDENT_ID_LEN);
}

/* /.falcon on a mounted volume: the record as one line of text. */
static cli_status write_falcon_file(const char *mnt, ident_role role,
                                    const uint8_t id[IDENT_ID_LEN])
{
    char path[MKS_PATH_MAX];
    char text[IDENT_TEXT_MAX];
    ident_rec r;
    size_t n;
    cli_status rc;

    make_record(&r, role, id);
    n = ident_encode_text(&r, text, sizeof text);
    if (n == 0u)
        return set_error(CLI_ERR_INTERNAL, "the %s record did not encode",
                         ident_role_name(role));
    rc = util_join(path, sizeof path, mnt, IDENT_FILE + 1);
    if (rc != CLI_OK)
        return rc;
    return util_write_file(path, text, n, 0644);
}

/* The LUKS2 token: read without a key, kept by cryptsetup's own operations,
 * shown by `cryptsetup token export`. */
static cli_status write_shelf_token(const char *dev,
                                    const uint8_t id[IDENT_ID_LEN])
{
    char json[160];
    char hex[33];
    int n;

    records_id_hex(id, hex);
    n = snprintf(json, sizeof json,
                 "{\"type\":\"falcon\",\"keyslots\":[],\"version\":%u,"
                 "\"role\":\"shelf\",\"install_id\":\"%s\"}",
                 (unsigned)IDENT_VERSION, hex);
    if (n < 0 || (size_t)n >= sizeof json)
        return set_error(CLI_ERR_INTERNAL, "the shelf token did not fit");
    log_info("p3: falcon token (role shelf)");
    return proc_input_l(json, (size_t)n, "cryptsetup", "token", "import",
                        dev, PROC_END);
}

/* One mkfs invocation, chosen by name. The label flag is not shared across
 * filesystems (mkfs.exfat and mkfs.ext4 spell it the same way by luck, not by
 * standard), so a new target adds a row here rather than a special case at
 * every call site. */
static cli_status make_fs(const char *fs, const char *label, const char *dev)
{
    if (strcmp(fs, "exfat") == 0)
        return proc_runl_quiet("mkfs.exfat", "-n", label, dev, PROC_END);
    if (strcmp(fs, "ext4") == 0)
        return proc_runl_quiet("mkfs.ext4", "-q", "-L", label, dev, PROC_END);
    if (strcmp(fs, "fat32") == 0)
        return proc_runl_quiet("mkfs.fat", "-F", "32", "-n", label, dev,
                               PROC_END);
    if (strcmp(fs, "btrfs") == 0)
        return proc_runl_quiet("mkfs.btrfs", "-q", "-f", "-L", label, dev,
                               PROC_END);
    if (strcmp(fs, "xfs") == 0)
        return proc_runl_quiet("mkfs.xfs", "-q", "-f", "-L", label, dev,
                               PROC_END);
    return set_error(CLI_ERR_INTERNAL, "no mkfs rule for %s", fs);
}

static cli_status make_filesystems(const mks_disk *d, const mks_pass *pass,
                                   const fs_plan *plan, uint32_t p1_reserve,
                                   const uint8_t id[IDENT_ID_LEN])
{
    char mapper[64];
    char mapper_path[MKS_PATH_MAX];
    char reserve[16];
    cli_status rc;

    /* -R: the reserved sectors hold BIOS stage 3 and the next-boot marker,
     * outside every file (DESIGN Section 3.3). */
    (void)snprintf(reserve, sizeof reserve, "%u", (unsigned)p1_reserve);
    log_info("p1: FAT32 (the ESP the firmware boots), %s reserved sectors",
             reserve);
    rc = proc_runl_quiet("mkfs.fat", "-F", "32", "-R", reserve, "-n",
                         "FALCONESP", d->part[0], PROC_END);
    if (rc != CLI_OK)
        return rc;

    log_info("p2: %s (the drag-and-drop ISO library)", plan->p2_fs);
    rc = make_fs(plan->p2_fs, MKS_LABEL_P2, d->part[1]);
    if (rc != CLI_OK)
        return rc;

    if (!plan->has_p3)
        return CLI_OK;

    /* DESIGN Section 3: p3's encryption is the default, not a requirement.
     * Plaintext means no keyslot to format and no mapper to open; the
     * filesystem goes straight onto the partition, and the consequences were
     * printed before any of this ran. */
    if (plan->p3_plain) {
        log_info("p3: %s, PLAINTEXT (no LUKS: --p3-plain)", plan->p3_fs);
        rc = make_fs(plan->p3_fs, MKS_LABEL_P3, d->part[2]);
        if (rc != CLI_OK)
            return rc;
        goto p4;
    }

    /* p3's argon2id keyslot, at the stick's fixed cost (mkstick.h,
     * MKS_STICK_KDF_*). This is the one cryptsetup invocation whose every
     * flag matters: a default luksFormat benchmarks this host and picks a
     * cost sized for it, up to a gigabyte, which the next machine the stick
     * boots may not have; and the loaders decrypt aes-xts-plain64 and
     * nothing else. */
    log_info("p3: LUKS2 (argon2id, %d MiB, time %d, %d lanes) + %s",
             MKS_STICK_KDF_MEMORY_KIB / 1024, MKS_STICK_KDF_TIME,
             MKS_STICK_KDF_LANES, plan->p3_fs);
    rc = proc_input_l(pass->buf, pass->len, "cryptsetup", "luksFormat",
                      "--type", "luks2",
                      "--pbkdf", "argon2id",
                      "--pbkdf-memory", MKS_STR(MKS_STICK_KDF_MEMORY_KIB),
                      "--pbkdf-force-iterations",
                      MKS_STR(MKS_STICK_KDF_TIME),
                      "--pbkdf-parallel", MKS_STR(MKS_STICK_KDF_LANES),
                      "--cipher", "aes-xts-plain64",
                      "--key-size", "512",
                      "--batch-mode", d->part[2], "-", PROC_END);
    if (rc != CLI_OK)
        return rc;
    rc = write_shelf_token(d->part[2], id);
    if (rc != CLI_OK)
        return rc;

    (void)snprintf(mapper, sizeof mapper, "falcon-mkstick-p3-%d",
                   (int)getpid());
    rc = proc_input_l(pass->buf, pass->len, "cryptsetup", "open",
                      d->part[2], mapper, "-", PROC_END);
    if (rc != CLI_OK)
        return rc;
    rc = cleanup_push_crypt(mapper);
    if (rc != CLI_OK) {
        (void)proc_runl_quiet("cryptsetup", "close", mapper, PROC_END);
        return rc;
    }
    (void)snprintf(mapper_path, sizeof mapper_path, "/dev/mapper/%s", mapper);
    rc = make_fs(plan->p3_fs, MKS_LABEL_P3, mapper_path);
    if (rc != CLI_OK)
        return rc;
    rc = cleanup_pop();                    /* close the mapper */
    if (rc != CLI_OK)
        return rc;

p4:
    if (!plan->has_p4)
        return CLI_OK;
    /* p4 keeps cryptsetup's own argon2id cost, benchmarked here, because it
     * is unlocked by the Linux kernel inside the UKI's initramfs (DESIGN
     * Section 3), on a machine that has booted, with its threads. The
     * loaders never touch it. p4 is encrypted whether or not p3 is: it holds root and home, the
     * loader never reads it, and --p3-plain is a statement about the UKI
     * shelf alone. */
    log_info("p4: LUKS2 (argon2id, stock defaults) + ext4");
    rc = proc_input_l(pass->buf, pass->len, "cryptsetup", "luksFormat",
                      "--type", "luks2", "--batch-mode", d->part[3], "-",
                      PROC_END);
    if (rc != CLI_OK)
        return rc;

    (void)snprintf(mapper, sizeof mapper, "falcon-mkstick-p4-%d",
                   (int)getpid());
    rc = proc_input_l(pass->buf, pass->len, "cryptsetup", "open",
                      d->part[3], mapper, "-", PROC_END);
    if (rc != CLI_OK)
        return rc;
    rc = cleanup_push_crypt(mapper);
    if (rc != CLI_OK) {
        (void)proc_runl_quiet("cryptsetup", "close", mapper, PROC_END);
        return rc;
    }
    (void)snprintf(mapper_path, sizeof mapper_path, "/dev/mapper/%s", mapper);
    rc = proc_runl_quiet("mkfs.ext4", "-q", "-L", MKS_LABEL_P4, mapper_path,
                         PROC_END);
    if (rc != CLI_OK)
        return rc;
    return cleanup_pop();
}

static cli_status mount_with(const char *device, const char *mountpoint,
                             const char *opts)
{
    cli_status rc = (opts != NULL)
        ? proc_runl_quiet("mount", "-o", opts, device, mountpoint, PROC_END)
        : proc_runl_quiet("mount", device, mountpoint, PROC_END);

    if (rc != CLI_OK)
        return rc;
    return cleanup_push_mount(mountpoint);
}

static cli_status mount_at(const char *device, const char *mountpoint)
{
    return mount_with(device, mountpoint, NULL);
}

/* FAT keeps no modes, so the 0600 the key is written with is the mount's,
 * not the file's: umask=0077 keeps it root's while this mount stands. */
static cli_status mount_shelf(const char *device, const char *mountpoint,
                              const fs_plan *plan)
{
    return mount_with(device, mountpoint,
                      strcmp(plan->p3_fs, "fat32") == 0 ? "umask=0077"
                                                         : NULL);
}

/* One architecture's Secure Boot chain on p1 (DESIGN Section 4): shim as
 * that architecture's removable-media loader, its MokManager, and our
 * signed loader under the next-stage name the shim has compiled in. One p1
 * carries x64's and AArch64's side by side; their names do not meet. */
typedef struct {
    const char *arch;                       /* "x64" or "aa64" */
    const char *loader;                     /* the unsigned loader */
    char boot_name[16];                     /* BOOTX64.EFI, BOOTAA64.EFI */
    char shim[MKS_PATH_MAX];
    char mm[MKS_PATH_MAX];
    char mm_name[SHIM_NEXT_STAGE_MAX];
    char next[SHIM_NEXT_STAGE_MAX];
    char signed_loader[MKS_PATH_MAX];
} esp_chain;

/* Finds the chain's shim and MokManager, and reads the names out of the
 * shim (DESIGN Section 4: a shim swap stays a data change). */
static cli_status chain_prepare(esp_chain *c, const char *shim_dir)
{
    cli_status rc;
    size_t i;

    (void)snprintf(c->boot_name, sizeof c->boot_name, "BOOT%s.EFI", c->arch);
    for (i = 4; c->boot_name[i] != '.'; i++)
        c->boot_name[i] = (char)toupper((unsigned char)c->boot_name[i]);
    rc = shim_find(shim_dir, c->arch, c->shim, sizeof c->shim);
    if (rc == CLI_OK)
        rc = shim_next_stage_name(c->shim, c->next, sizeof c->next);
    if (rc == CLI_OK)
        rc = shim_mokmanager_name(c->shim, c->mm_name, sizeof c->mm_name);
    if (rc == CLI_OK)
        rc = shim_find_mokmanager(c->shim, c->arch, c->mm_name, c->mm,
                                  sizeof c->mm);
    if (rc != CLI_OK)
        return rc;
    log_info("shim (%s): %s", c->arch, c->shim);
    log_info("  next stage compiled in: %s", c->next);
    log_info("  MokManager:             %s", c->mm_name);
    return CLI_OK;
}

/* p1: every chain, the public certificate and the boot record. */
static cli_status install_esp(const mks_disk *d, const char *mnt,
                              const esp_chain *chains, size_t n,
                              const mok_keys *keys,
                              const uint8_t id[IDENT_ID_LEN])
{
    ident_rec rec;
    char bootdir[MKS_PATH_MAX];
    char dst[MKS_PATH_MAX];
    cli_status rc;
    size_t i;

    rc = mount_at(d->part[0], mnt);
    if (rc != CLI_OK)
        return rc;

    rc = util_join(bootdir, sizeof bootdir, mnt, MKS_ESP_BOOT_DIR);
    if (rc == CLI_OK)
        rc = util_mkdir_p(bootdir, 0755);
    for (i = 0; i < n && rc == CLI_OK; i++) {
        const esp_chain *c = &chains[i];

        log_info("p1: staging %s: shim -> %s -> %s", c->boot_name,
                 c->mm_name, c->next);
        rc = util_join(dst, sizeof dst, bootdir, c->boot_name);
        if (rc == CLI_OK)
            rc = util_copy_file(c->shim, dst, 0644);
        if (rc == CLI_OK)
            rc = util_join(dst, sizeof dst, bootdir, c->mm_name);
        if (rc == CLI_OK)
            rc = util_copy_file(c->mm, dst, 0644);
        if (rc == CLI_OK)
            rc = util_join(dst, sizeof dst, bootdir, c->next);
        if (rc == CLI_OK)
            rc = util_copy_file(c->signed_loader, dst, 0644);
    }

    /* The PUBLIC certificate, and only ever the public one. DESIGN Section 4
     * puts it at the root of p1 so MokManager can be pointed at it on first
     * boot; DESIGN Section 7.5 is why its private half is not within a mile
     * of this partition. */
    if (rc == CLI_OK)
        rc = util_join(dst, sizeof dst, mnt, MKS_ESP_CERT_NAME);
    if (rc == CLI_OK)
        rc = util_copy_file(keys->cer, dst, 0644);

    if (rc != CLI_OK) {
        (void)cleanup_pop();
        return rc;
    }
    rc = cleanup_pop();
    if (rc != CLI_OK)
        return rc;

    /* After the unmount, so nothing the kernel holds of the boot sector is
     * written back over the record. */
    log_info("p1: boot record (stage 3 at sector %u, marker at sector %u)",
             (unsigned)BOOTPART_STAGE3_SECTOR,
             (unsigned)BOOTPART_MARKER_SECTOR);
    make_record(&rec, IDENT_ROLE_BOOT, id);
    return records_write_boot(d->part[0], 0, &rec);
}

/* p3: the UKI shelf and the private key (DESIGN Sections 3 and 7.5).
 *
 * The plaintext variant differs in exactly two places, both stated in DESIGN
 * Section 3: there is no mapper to open, and the MOK private key does NOT go
 * on the stick. The second is the key model's invariant holding rather than
 * bending: the private key lives encrypted or it does not live on the stick
 * at all, so a plaintext shelf gets the public certificate and nothing else,
 * and the private half is the user's to keep (--key-out, required for this
 * flag). */
static cli_status install_shelf(const cli_args *a, const mks_disk *d,
                                const char *mnt, const mks_pass *pass,
                                const mok_keys *keys, const fs_plan *plan,
                                const char *const *apps, size_t n_apps,
                                const uint8_t id[IDENT_ID_LEN])
{
    char mapper[64];
    char mapper_path[MKS_PATH_MAX];
    char ukidir[MKS_PATH_MAX];
    char dst[MKS_PATH_MAX];
    size_t n = cli_count(a, "uki");
    size_t i;
    int mapped = 0;
    cli_status rc;

    if (plan->p3_plain) {
        rc = mount_shelf(d->part[2], mnt, plan);
        if (rc != CLI_OK)
            return rc;
    } else {
        (void)snprintf(mapper, sizeof mapper, "falcon-mkstick-p3-%d",
                       (int)getpid());
        rc = proc_input_l(pass->buf, pass->len, "cryptsetup", "open",
                          d->part[2], mapper, "-", PROC_END);
        if (rc != CLI_OK)
            return rc;
        rc = cleanup_push_crypt(mapper);
        if (rc != CLI_OK) {
            (void)proc_runl_quiet("cryptsetup", "close", mapper, PROC_END);
            return rc;
        }
        mapped = 1;
        (void)snprintf(mapper_path, sizeof mapper_path, "/dev/mapper/%s",
                       mapper);

        rc = mount_shelf(mapper_path, mnt, plan);
        if (rc != CLI_OK) {
            (void)cleanup_pop();
            return rc;
        }
    }

    rc = util_join(ukidir, sizeof ukidir, mnt, MKS_P3_UKI_DIR);
    if (rc == CLI_OK)
        rc = util_mkdir_p(ukidir, 0755);

    /* The --uki images, then the appliances: one list, one rule. */
    for (i = 0; i < n + n_apps && rc == CLI_OK; i++) {
        const char *src = i < n ? cli_at(a, "uki", i) : apps[i - n];

        rc = util_join(dst, sizeof dst, ukidir, util_basename(src));
        if (rc != CLI_OK)
            break;
        if (util_is_file(dst)) {
            rc = set_error(CLI_ERR_EXISTS,
                           "two UKIs for p3 have the basename %s (an "
                           "appliance belongs in --appliance, not --uki)",
                           util_basename(src));
            break;
        }
        log_info("p3: signing and staging %s", util_basename(src));
        /* Signed on the way in, never staged unsigned: an unsigned UKI on p3
         * is refused by the platform under Secure Boot, and the user would
         * only find out at the boot menu. */
        rc = mok_sign(keys, src, dst);
    }

    /* The private key, at mode 0600, inside the LUKS volume and nowhere else
     * (DESIGN Section 7.5). This is the one copy that travels with the stick;
     * the signing appliance and a future `sign` run read it from here after
     * unlocking p3 with the same passphrase the loader asks for.
     *
     * On a plaintext shelf this step does not happen at all. Writing the key
     * here would put it on a partition anyone can read, which is the one
     * thing the key model does not permit. */
    if (rc == CLI_OK && !plan->p3_plain) {
        log_info("p3: MOK private key -> %s (0600, inside the LUKS volume)",
                 MKS_P3_KEY_NAME);
        rc = util_join(dst, sizeof dst, mnt, MKS_P3_KEY_NAME);
        if (rc == CLI_OK)
            rc = util_copy_file(keys->key, dst, 0600);
    }
    if (rc == CLI_OK)
        rc = util_join(dst, sizeof dst, mnt, MKS_P3_CERT_NAME);
    if (rc == CLI_OK)
        rc = util_copy_file(keys->crt, dst, 0644);
    /* A plaintext shelf's record is a file; an encrypted one's is the token
     * written beside its keyslot. */
    if (rc == CLI_OK && plan->p3_plain) {
        log_info("p3: %s (role shelf)", IDENT_FILE);
        rc = write_falcon_file(mnt, IDENT_ROLE_SHELF, id);
    }

    if (rc != CLI_OK) {
        (void)cleanup_pop();               /* umount */
        if (mapped)
            (void)cleanup_pop();           /* close */
        return rc;
    }
    rc = cleanup_pop();
    if (rc != CLI_OK) {
        if (mapped)
            (void)cleanup_pop();
        return rc;
    }
    return mapped ? cleanup_pop() : CLI_OK;
}

/* p2: the reserved directory of DESIGN Section 6.2, with the blessed-artifact
 * skeleton of Section 8.1 inside it. Created empty so that the bless tool and
 * the signing appliance have somewhere to write without having to invent the
 * layout, and so the loader's manifest read degrades to "nothing is blessed"
 * rather than to an error about a missing directory. */
static cli_status install_iso_library(const mks_disk *d, const char *mnt,
                                      const uint8_t id[IDENT_ID_LEN])
{
    char dir[MKS_PATH_MAX];
    cli_status rc;

    log_info("p2: creating /%s", MKS_P2_BLESSED_DIR);
    rc = mount_at(d->part[1], mnt);
    if (rc != CLI_OK)
        return rc;

    rc = util_join(dir, sizeof dir, mnt, MKS_P2_BLESSED_DIR);
    if (rc == CLI_OK)
        rc = util_mkdir_p(dir, 0755);
    if (rc == CLI_OK) {
        log_info("p2: %s (role library)", IDENT_FILE);
        rc = write_falcon_file(mnt, IDENT_ROLE_LIBRARY, id);
    }

    if (rc != CLI_OK) {
        (void)cleanup_pop();
        return rc;
    }
    return cleanup_pop();
}

/* ---- the command ---- */

/* The signing appliances p3 gets (DESIGN Section 7.5): by default each
 * one there is, for the machines the stick boots; named, or refused. The
 * appliance reads the private key off an encrypted p3, so a plaintext
 * shelf gets none. */
static cli_status choose_appliances(const cli_args *a, const fs_plan *plan,
                                    size_t n_chains, const char **apps,
                                    size_t *n_apps)
{
    static const struct {
        const char *opt;
        const char *dflt;
        size_t chains;      /* staged by default when this many chains */
    } want[2] = {
        { "appliance", DEFAULT_APPLIANCE, 1 },
        { "appliance-aa64", DEFAULT_APPLIANCE_AA64, 2 },
    };
    size_t i;

    *n_apps = 0;
    if (!plan->has_p3 || cli_flag(a, "no-appliance"))
        return CLI_OK;
    for (i = 0; i < 2; i++) {
        const char *named = cli_value(a, want[i].opt, NULL);
        const char *path = named != NULL ? named : want[i].dflt;

        if (plan->p3_plain) {
            if (named != NULL)
                return set_error(CLI_ERR_USAGE, "--%s with --p3-plain: the "
                                 "appliance reads the MOK private key off an "
                                 "encrypted p3", want[i].opt);
            continue;
        }
        if (named == NULL && n_chains < want[i].chains)
            continue;
        if (!util_is_file(path)) {
            if (named != NULL)
                return set_error(CLI_ERR_NOTFOUND, "no appliance at %s",
                                 named);
            log_warn("no signing appliance at %s: this stick blesses on a "
                     "host alone (make %s, or --no-appliance)", path,
                     i == 0 ? "appliance" : "appliance-aa64");
            continue;
        }
        apps[(*n_apps)++] = path;
    }
    return CLI_OK;
}

/* p3 holds the LUKS2 header, then everything staged on it, and room for a
 * filesystem's own metadata. */
static cli_status shelf_fits(const cli_args *a, const layout *plan,
                             const char *const *apps, size_t n_apps)
{
    uint64_t need = (uint64_t)24 << 20;
    char have[32];
    char want[32];
    struct stat st;
    size_t i;

    for (i = 0; i < cli_count(a, "uki"); i++) {
        if (stat(cli_at(a, "uki", i), &st) == 0)
            need += (uint64_t)st.st_size;
    }
    for (i = 0; i < n_apps; i++) {
        if (stat(apps[i], &st) == 0)
            need += (uint64_t)st.st_size;
    }
    if (plan->size[2] >= need)
        return CLI_OK;
    return set_error(CLI_ERR_RANGE, "p3 (%s) cannot hold what goes on it "
                     "(%s with its LUKS2 header); raise --p3-size, or pass "
                     "--no-appliance",
                     util_format_size(plan->size[2], have, sizeof have),
                     util_format_size(need, want, sizeof want));
}

/* The stick the command line describes. `given` is a passphrase the
 * dialogue asked for already; NULL prompts here when one is needed. */
static cli_status create_build(const cli_args *a, const mks_pass *given)
{
    const char *target = a->pos[0];
    const char *shim_dir = cli_value(a, "shim", DEFAULT_SHIM_DIR);
    const char *loader = cli_value(a, "loader", DEFAULT_LOADER);
    const char *loader_aa64 = cli_value(a, "loader-aa64", NULL);
    const char *cn = cli_value(a, "cn", MOK_DEFAULT_CN);
    const char *cert_out = cli_value(a, "cert-out", NULL);
    const char *key_out = cli_value(a, "key-out", NULL);
    const char *key_in = cli_value(a, "key", NULL);
    const char *cert_in = cli_value(a, "cert", NULL);
    const char *stage3 = cli_value(a, "stage3", DEFAULT_STAGE3);
    const int force = cli_flag(a, "force");
    uint8_t install_id[IDENT_ID_LEN];
    char idhex[33];
    uint32_t reserve;
    fs_plan plan_fs;
    esp_chain chains[2];
    size_t n_chains = 1;
    char tmpdir[] = "/tmp/falcon-mkstick.XXXXXX";
    char keydir[MKS_PATH_MAX];
    char mntdir[MKS_PATH_MAX];
    char sizetext[32];
    mks_disk disk;
    mks_pass pass;
    mok_keys keys;
    layout plan;
    const char *apps[2];
    size_t n_apps = 0;
    cli_status rc;
    size_t i;

    memset(&pass, 0, sizeof pass);
    memset(&keys, 0, sizeof keys);
    memset(&plan, 0, sizeof plan);

    rc = mkstick_guid_selfcheck();
    if (rc != CLI_OK)
        return rc;

    if ((key_in == NULL) != (cert_in == NULL))
        return set_error(CLI_ERR_USAGE, "--key and --cert go together");
    if (key_in != NULL && cli_value(a, "cn", NULL) != NULL)
        return set_error(CLI_ERR_USAGE, "--cn names a new MOK; --key brings "
                         "one whose certificate is already made");
    /* Before the first byte is written: a key that does not match its
     * certificate would leave a wiped disk and a stick nothing trusts. */
    if (key_in != NULL) {
        rc = mok_check_pair(key_in, cert_in);
        if (rc != CLI_OK)
            return rc;
    }
    /* --key-out writes falcon-mok.key over whatever is there, and a key it
     * replaced is a stick nothing can sign for any more. */
    if (key_out != NULL) {
        char there[MKS_PATH_MAX];
        char a_real[MKS_PATH_MAX];
        char b_real[MKS_PATH_MAX];

        rc = util_join(there, sizeof there, key_out, MKS_P3_KEY_NAME);
        if (rc != CLI_OK)
            return rc;
        if (util_is_file(there) &&
            (key_in == NULL || realpath(there, a_real) == NULL ||
             realpath(key_in, b_real) == NULL ||
             strcmp(a_real, b_real) != 0))
            return set_error(CLI_ERR_EXISTS, "%s holds a MOK key already; "
                             "pass it as --key and --cert, or choose another "
                             "--key-out", there);
    }

    plan_fs.has_p3 = !cli_flag(a, "no-p3");
    plan_fs.has_p4 = plan_fs.has_p3 && !cli_flag(a, "no-p4");
    plan_fs.p3_plain = cli_flag(a, "p3-plain");
    /* DESIGN Section 3: no p3 is a stick that boots media and nothing else,
     * and p4 is the root the shelf's UKI boots, so it goes with p3. */
    if (!plan_fs.has_p3) {
        static const char *const shelf_opts[] = {
            "no-p4", "p3-plain", "p3-fs", "p3-size", "p4-size", "uki",
            "passphrase-file", "appliance", "appliance-aa64"
        };

        for (i = 0; i < sizeof shelf_opts / sizeof shelf_opts[0]; i++) {
            if (cli_flag(a, shelf_opts[i]))
                return set_error(CLI_ERR_USAGE, "--no-p3 makes no shelf: "
                                 "--%s has nothing to act on", shelf_opts[i]);
        }
        if (key_out == NULL)
            return set_error(CLI_ERR_USAGE,
                             "--no-p3 leaves the MOK private key nowhere to "
                             "live. Pass --key-out <dir> to keep it on this "
                             "host, or drop --no-p3");
    } else if (!plan_fs.has_p4 && cli_value(a, "p4-size", NULL) != NULL) {
        return set_error(CLI_ERR_USAGE, "--no-p4 makes no p4: --p4-size has "
                         "nothing to size");
    }
    rc = fs_choose(a, "p2-fs", p2_implemented,
                   sizeof p2_implemented / sizeof p2_implemented[0], "exfat",
                   &plan_fs.p2_fs);
    if (rc != CLI_OK)
        return rc;
    rc = fs_choose(a, "p3-fs", p3_implemented,
                   sizeof p3_implemented / sizeof p3_implemented[0], "ext4",
                   &plan_fs.p3_fs);
    if (rc != CLI_OK)
        return rc;

    if (strcmp(plan_fs.p2_fs, "fat32") == 0) {
        cli_log_blank();
        log_warn("--p2-fs fat32: no file on p2 can be 4 GiB or larger, which "
                 "rules out");
        log_warn("  most Windows ISOs. A fragmented ISO with more than %u "
                 "runs boots", (unsigned)EXTMAP_MAX_EXTENTS);
        log_warn("  without falcon-hook (DESIGN Section 6.2).");
    }

    if (plan_fs.p3_plain) {
        /* DESIGN Section 3 asks for the consequences to be stated at creation
         * time rather than discovered later, and they are stated before the
         * first byte is written, because the one that matters is a refusal:
         * with no encrypted shelf the private key has nowhere on the stick to
         * live, so it must have somewhere on the HOST to live or it dies with
         * this process, whose memory holds the only copy, and the stick can
         * never be given another signed UKI. */
        if (key_out == NULL)
            return set_error(CLI_ERR_USAGE,
                             "--p3-plain leaves the MOK private key nowhere "
                             "to live. Pass --key-out <dir> to keep it on "
                             "this host, or drop --p3-plain");
        cli_log_blank();
        log_warn("--p3-plain: p3 will be PLAINTEXT. What that means:");
        log_warn("  - no on-stick MOK private key, so NO SIGNING APPLIANCE on "
                 "this stick;");
        log_warn("  - blessing media and signing UKIs is external-host only, "
                 "from --key-out;");
        log_warn("  - the loader asks for no passphrase and hands no "
                 "credential on, so the");
        log_warn("    initramfs prompts for p4 itself;");
        log_warn("  - integrity is unchanged (the UKI is still signed and "
                 "shim still verifies it);");
        log_warn("  - confidentiality of the UKI, its initramfs and the "
                 "appliance is given up.");
        cli_log_blank();
    }

    for (i = 0; i < sizeof required_tools / sizeof required_tools[0]; i++) {
        if (!proc_exists(required_tools[i]))
            return set_error(CLI_ERR_NOTFOUND,
                             "%s is not on PATH; mkstick shells out to it "
                             "rather than reimplementing it (DESIGN Section "
                             "8)", required_tools[i]);
    }
    if (plan_fs.has_p3 && mkfs_tool(plan_fs.p3_fs) != NULL &&
        !proc_exists(mkfs_tool(plan_fs.p3_fs)))
        return set_error(CLI_ERR_NOTFOUND, "--p3-fs %s needs %s on PATH",
                         plan_fs.p3_fs, mkfs_tool(plan_fs.p3_fs));

    /* Loop devices, device-mapper and mount are all root-only, and finding
     * that out three steps in would leave a partitioned, unformatted stick. */
    if (geteuid() != 0)
        return set_error(CLI_ERR_PERM,
                         "mkstick create needs root: it attaches loop "
                         "devices, opens LUKS mappings and mounts "
                         "filesystems");

    rc = ensure_target(a, &disk, target);
    if (rc != CLI_OK)
        return rc;

    if (disk.is_block) {
        disk_describe(&disk);
        if (!force)
            return set_error(CLI_ERR_PERM,
                             "%s is a block device and every byte on it will "
                             "be destroyed; pass --force once you have "
                             "checked the model and size above", disk.path);
        rc = disk_check_not_mounted(&disk);
        if (rc != CLI_OK)
            return rc;
    } else {
        disk_describe(&disk);
    }

    rc = refuse_existing(&disk, force);
    if (rc != CLI_OK)
        return rc;

    rc = plan_layout(a, disk.size, &plan_fs, &plan);
    if (rc != CLI_OK)
        return rc;
    /* mkfs.xfs makes nothing under 300 MB, and the LUKS2 header comes out
     * of the partition first. */
    if (plan_fs.has_p3 && strcmp(plan_fs.p3_fs, "xfs") == 0 &&
        plan.size[2] < MKS_MIN_P3_XFS)
        return set_error(CLI_ERR_RANGE, "--p3-fs xfs needs --p3-size %s or "
                         "more", util_format_size(MKS_MIN_P3_XFS, sizetext,
                                                  sizeof sizetext));
    for (i = 0; i < MKS_PARTS; i++) {
        if (plan.size[i] != 0)
            log_info("  p%zu %s", i + 1u,
                     util_format_size(plan.size[i], sizetext,
                                      sizeof sizetext));
    }

    if (!util_is_file(loader))
        return set_error(CLI_ERR_NOTFOUND,
                         "no loader at %s (run make), or pass --loader",
                         loader);
    memset(chains, 0, sizeof chains);
    chains[0].arch = "x64";
    chains[0].loader = loader;
    rc = chain_prepare(&chains[0], shim_dir);
    if (rc != CLI_OK)
        return rc;

    /* AArch64 beside it when its loader and shim are both here: named, and
     * a stick that cannot have it is an error; by default, said and left
     * out. */
    chains[1].arch = "aa64";
    chains[1].loader = loader_aa64 != NULL ? loader_aa64 : DEFAULT_LOADER_AA64;
    if (cli_flag(a, "no-aa64")) {
        if (loader_aa64 != NULL ||
            cli_value(a, "appliance-aa64", NULL) != NULL)
            return set_error(CLI_ERR_USAGE, "--no-aa64 leaves out the "
                             "AArch64 chain: --%s has nothing to act on",
                             loader_aa64 != NULL ? "loader-aa64"
                                                 : "appliance-aa64");
    } else if (!util_is_file(chains[1].loader)) {
        if (loader_aa64 != NULL)
            return set_error(CLI_ERR_NOTFOUND, "no AArch64 loader at %s",
                             loader_aa64);
        log_warn("no AArch64 loader at %s: the stick boots x86-64 machines "
                 "only", chains[1].loader);
    } else if (chain_prepare(&chains[1], shim_dir) != CLI_OK) {
        if (loader_aa64 != NULL)
            return CLI_ERR_NOTFOUND;
        log_warn("%s; the stick boots x86-64 machines only", cli_error_msg());
        cli_error_clear();
    } else {
        n_chains = 2;
    }

    for (i = 0; i < cli_count(a, "uki"); i++) {
        const char *u = cli_at(a, "uki", i);

        if (!util_is_file(u))
            return set_error(CLI_ERR_NOTFOUND, "no UKI at %s", u);
    }

    rc = choose_appliances(a, &plan_fs, n_chains, apps, &n_apps);
    if (rc != CLI_OK)
        return rc;
    if (plan_fs.has_p3) {
        rc = shelf_fits(a, &plan, apps, n_apps);
        if (rc != CLI_OK)
            return rc;
    }

    reserve = p1_reserved(stage3);
    if (reserve == 0u)
        return set_error(CLI_ERR_RANGE,
                         "%s is too large for a FAT reserved area", stage3);
    rc = records_new_id(install_id);
    if (rc != CLI_OK)
        return rc;
    records_id_hex(install_id, idhex);
    log_info("install ID: %s", idhex);

    /* A passphrase opens LUKS2: an encrypted p3, or p4. */
    if ((plan_fs.has_p3 && !plan_fs.p3_plain) || plan_fs.has_p4) {
        if (given != NULL)
            pass = *given;
        else
            rc = pass_acquire(&pass, cli_value(a, "passphrase-file", NULL));
        if (rc != CLI_OK)
            return rc;
    }

    /* Everything below leaves state behind on failure, so from here on every
     * exit goes through `out`. */
    if (mkdtemp(tmpdir) == NULL) {
        rc = set_error_errno(CLI_ERR_IO, "creating a private work directory");
        goto out;
    }
    rc = util_join(keydir, sizeof keydir, tmpdir, "keys");
    if (rc == CLI_OK)
        rc = util_mkdir_p(keydir, 0700);
    if (rc == CLI_OK)
        rc = cleanup_push_shreddir(keydir);
    if (rc == CLI_OK)
        rc = util_join(mntdir, sizeof mntdir, tmpdir, "mnt");
    if (rc == CLI_OK)
        rc = util_mkdir_p(mntdir, 0700);
    if (rc == CLI_OK)
        rc = cleanup_push_rmdir(mntdir);
    if (rc != CLI_OK)
        goto out;

    rc = write_partition_table(&disk, &plan, n_parts(&plan_fs));
    if (rc != CLI_OK)
        goto out;

    rc = disk_attach(&disk);
    if (rc != CLI_OK)
        goto out;
    if (disk.is_block && proc_exists("partprobe"))
        (void)proc_runl_quiet("partprobe", disk.base, PROC_END);
    rc = disk_settle(&disk, n_parts(&plan_fs));
    if (rc != CLI_OK)
        goto out;

    rc = make_filesystems(&disk, &pass, &plan_fs, reserve, install_id);
    if (rc != CLI_OK)
        goto out;

    rc = mok_paths(&keys, keydir);
    if (rc == CLI_OK)
        rc = mok_key_in_memory(&keys);
    if (rc != CLI_OK)
        goto out;
    if (key_in != NULL)
        rc = mok_import(&keys, key_in, cert_in);
    else
        rc = mok_generate(&keys, cn);
    if (rc != CLI_OK)
        goto out;

    for (i = 0; i < n_chains; i++) {
        char name[48];

        (void)snprintf(name, sizeof name, "falcon-boot-%s-signed.efi",
                       chains[i].arch);
        rc = util_join(chains[i].signed_loader,
                       sizeof chains[i].signed_loader, keydir, name);
        if (rc != CLI_OK)
            goto out;
        log_info("signing the %s loader with the MOK", chains[i].arch);
        rc = mok_sign(&keys, chains[i].loader, chains[i].signed_loader);
        if (rc != CLI_OK)
            goto out;
    }

    rc = install_esp(&disk, mntdir, chains, n_chains, &keys, install_id);
    if (rc != CLI_OK)
        goto out;

    if (plan_fs.has_p3) {
        rc = install_shelf(a, &disk, mntdir, &pass, &keys, &plan_fs, apps,
                           n_apps, install_id);
        if (rc != CLI_OK)
            goto out;
    }

    rc = install_iso_library(&disk, mntdir, install_id);
    if (rc != CLI_OK)
        goto out;

    if (cert_out != NULL) {
        /* PEM, not the DER copy that went to p1: DER is what MokManager's
         * enrollment UI reads, PEM is what every host-side tool that might
         * want this certificate (sbverify, virt-fw-vars) takes. */
        rc = util_copy_file(keys.crt, cert_out, 0644);
        if (rc != CLI_OK)
            goto out;
        log_info("public certificate (PEM) also written to %s", cert_out);
    }
    if (key_out != NULL) {
        char dst[MKS_PATH_MAX];

        rc = util_mkdir_p(key_out, 0700);
        if (rc == CLI_OK)
            rc = util_join(dst, sizeof dst, key_out, MKS_P3_KEY_NAME);
        if (rc == CLI_OK)
            rc = util_copy_file(keys.key, dst, 0600);
        if (rc == CLI_OK)
            rc = util_join(dst, sizeof dst, key_out, MKS_P3_CERT_NAME);
        if (rc == CLI_OK)
            rc = util_copy_file(keys.crt, dst, 0644);
        if (rc != CLI_OK)
            goto out;
        /* Section 7.5's external-host signing route. Worth saying out loud:
         * this is a SECOND copy of the private key, outside the LUKS volume,
         * and it is now the user's to protect. */
        log_warn("a copy of the MOK PRIVATE key is now at %s/%s, outside any "
                 "encryption; protect it or delete it", key_out,
                 MKS_P3_KEY_NAME);
    }

out:
    pass_wipe(&pass);
    mok_key_close(&keys);

    /* Unwind in order: mnt dir, key dir (shredded), loop device. cleanup_pop
     * reports its own failures; a successful build that cannot release its
     * loop device is still a failed run, because the next one would attach a
     * second. */
    while (cleanup_depth() > 0) {
        cli_status crc = cleanup_pop();

        if (crc != CLI_OK && rc == CLI_OK)
            rc = crc;
        else if (crc != CLI_OK)
            log_warn("%s", cli_error_msg());
    }
    if (rmdir(tmpdir) != 0)
        log_debug("leaving %s behind", tmpdir);

    if (rc == CLI_OK) {
        cli_log_blank();
        log_info("%s is ready (install ID %s).", disk.path, idhex);
        if (key_in != NULL)
            log_info("The MOK is the one from %s: a machine that enrolled "
                     "it boots this stick as it booted the last one.",
                     cert_in);
        else if (given == NULL)
            log_info("First boot with Secure Boot ON: in MokManager, "
                     "Enroll key from disk, FALCONESP, %s, Continue, Yes, "
                     "Reboot (Manual Section 3.1).", MKS_ESP_CERT_NAME);
        if (!plan_fs.has_p3)
            log_warn("no shelf: no personal OS and no signing appliance on "
                     "this stick, and the only copy of the MOK private key is "
                     "the one in %s.", key_out);
        else if (plan_fs.p3_plain)
            log_warn("p3 is PLAINTEXT: no signing appliance on this stick, "
                     "and the only copy of the MOK private key is the one in "
                     "%s.", key_out);
    }
    return rc;
}

/* ---- interactive create ---- */

/* What may be given with no target: where the parts come from, and the
 * passphrase file. Everything else is a question the dialogue asks. */
static const char *const preset_opts[] = {
    "shim", "loader", "loader-aa64", "stage3", "appliance", "appliance-aa64",
    "no-appliance", "passphrase-file", "cn"
};

static cli_status presets(const cli_args *a, const char **out, size_t cap,
                          size_t *n)
{
    static char spelled[CLI_MAX_OPTS][40];
    size_t i;

    *n = 0;
    for (i = 0; i < a->cmd->nopts && i < CLI_MAX_OPTS; i++) {
        const cli_opt *o = &a->cmd->opts[i];
        size_t k;
        int ok = 0;

        if (a->seen[i] == 0)
            continue;
        for (k = 0; k < sizeof preset_opts / sizeof preset_opts[0]; k++) {
            if (strcmp(o->name, preset_opts[k]) == 0)
                ok = 1;
        }
        if (!ok)
            return set_error(CLI_ERR_USAGE, "--%s is answered in the "
                             "dialogue; give a target to use it", o->name);
        if (*n + 2u > cap)
            return set_error(CLI_ERR_RANGE, "too many options");
        (void)snprintf(spelled[i], sizeof spelled[i], "--%s", o->name);
        out[(*n)++] = spelled[i];
        if (o->kind == CLI_OPT_VALUE)
            out[(*n)++] = cli_value(a, o->name, NULL);
    }
    return CLI_OK;
}

/* The passphrase, asked again when the two entries differ. */
static cli_status ask_pass(const cli_args *a, const cui_plan *p,
                           mks_pass *pass)
{
    const char *file = cli_value(a, "passphrase-file", NULL);
    cli_status rc = CLI_OK;
    int tries;

    if (file != NULL)
        return pass_acquire(pass, file);
    (void)printf("\nThe passphrase opens p3%s, at the boot menu%s.\n",
                 p->has_p4 ? " and p4" : "",
                 p->has_p4 ? " and in the personal OS" : "");
    (void)fflush(stdout);
    for (tries = 0; tries < 3; tries++) {
        rc = pass_acquire(pass, NULL);
        if (rc != CLI_ERR_INVALID)
            return rc;
        log_error("%s", cli_error_msg());
        cli_error_clear();
    }
    return set_error(CLI_ERR_INVALID, "no passphrase after three tries");
}

static cli_status create_interactive(const cli_args *a)
{
    static drv_entry drives[DRV_MAX];
    static cui_plan plan;
    const char *extra[2u * CLI_MAX_OPTS];
    char key_dir[MKS_PATH_MAX];
    char cwd[MKS_PATH_MAX];
    size_t n_extra = 0;
    size_t n_drives = 0;
    drv_env env;
    cui_io io;
    mks_pass pass;
    cli_args parsed;
    cli_status rc;

    memset(&pass, 0, sizeof pass);
    rc = presets(a, extra, sizeof extra / sizeof extra[0], &n_extra);
    if (rc != CLI_OK)
        return rc;
    if (geteuid() != 0)
        return set_error(CLI_ERR_PERM, "mkstick create needs root: it "
                         "attaches loop devices, opens LUKS mappings and "
                         "mounts filesystems");

    drv_env_default(&env);
    /* The core rig's interactive case offers a disk of its own. */
    if (getenv("FALCON_MKSTICK_SYS") != NULL)
        env.sys = getenv("FALCON_MKSTICK_SYS");
    if (getenv("FALCON_MKSTICK_DEV") != NULL)
        env.dev = getenv("FALCON_MKSTICK_DEV");
    rc = drv_list(&env, drives, DRV_MAX, &n_drives);
    if (rc != CLI_OK)
        return rc;

    if (getcwd(cwd, sizeof cwd) == NULL)
        (void)snprintf(cwd, sizeof cwd, ".");
    rc = util_join(key_dir, sizeof key_dir, cwd, "falcon-mok");
    if (rc != CLI_OK)
        return rc;

    io.in = stdin;
    io.out = stdout;
    io.drives = drives;
    io.n_drives = n_drives;
    io.prog = "falcon-boot-mkstick";
    io.key_dir = key_dir;
    rc = cui_ask(&io, &plan);
    if (rc == CLI_OK)
        rc = cui_build(&plan, extra, n_extra,
                       cli_value(a, "stage3", NULL));
    if (rc != CLI_OK)
        return rc;
    if (plan.has_p3) {
        rc = ask_pass(a, &plan, &pass);
        if (rc != CLI_OK)
            return rc;
    }
    if (!cui_confirm(&io, &plan)) {
        pass_wipe(&pass);
        return set_error(CLI_ERR_PERM, "not confirmed; nothing was written");
    }
    cli_log_blank();

    rc = cli_parse(&mks_cmd_create, "falcon-boot-mkstick", plan.argc,
                   plan.argv, &parsed);
    if (rc == CLI_OK)
        rc = create_build(&parsed, plan.has_p3 ? &pass : NULL);
    pass_wipe(&pass);
    if (rc == CLI_OK && plan.bios) {
        mks_bios_req req;

        memset(&req, 0, sizeof req);
        req.target = plan.drive->path;
        req.stage3 = cli_value(a, "stage3", NULL);
        req.no_backup = 1;
        cli_log_blank();
        rc = mks_bios_install(&req);
    }
    if (rc == CLI_OK)
        cui_first_boot(stdout, &plan);
    return rc;
}

static cli_status create_run(const cli_args *a)
{
    if (a->npos == 0)
        return create_interactive(a);
    return create_build(a, NULL);
}

const cli_cmd mks_cmd_create = {
    "create",
    "build a complete falcon-boot stick on a block device or image file",
    "[<target>]",
    create_opts,
    sizeof create_opts / sizeof create_opts[0],
    0, 1,
    "With no target, create asks: which drive, what goes on it, which\n"
    "loaders, which MOK, the passphrase, the UKIs, and filesystems and\n"
    "sizes. Removable drives are listed first; one this machine is using is\n"
    "listed and cannot be chosen. The summary prints the same stick as a\n"
    "command line. With no target, only --shim, --loader, --loader-aa64,\n"
    "--stage3, --appliance, --appliance-aa64, --no-appliance,\n"
    "--passphrase-file and --cn may be given.\n"
    "\n"
    "layout (DESIGN Section 3):\n"
    "  p1  ESP        FAT32          default 64M   shim, MokManager, loader, cert\n"
    "  p2  ISO lib    exFAT          half the rest drag-and-drop ISOs\n"
    "  p3  UKI shelf  LUKS2+ext4     default 1G    UKIs and the MOK private key\n"
    "  p4  root+home  LUKS2+ext4     the rest      never touched by EFI\n"
    "\n"
    "p3's keyslot is argon2id at the stick's fixed cost, which every machine\n"
    "the stick boots can meet (" MKS_STR(MKS_STICK_KDF_MEMORY_KIB) " KiB, time "
    MKS_STR(MKS_STICK_KDF_TIME) ", " MKS_STR(MKS_STICK_KDF_LANES) " lanes);\n"
    "p4 keeps cryptsetup's benchmarked argon2id because Linux opens it. Both\n"
    "share one passphrase.\n"
    "\n"
    "--no-p4 leaves out p4: a stick with a shelf for UKIs and blessing and no\n"
    "personal-OS root, p2 taking the space. --no-p3 leaves out p3 and p4: a\n"
    "stick that boots media and nothing else, blessed from a host, so it\n"
    "needs --key-out for the MOK private key.\n"
    "\n"
    "The signing appliance (Section 7.5) goes on an encrypted p3 by default,\n"
    "signed with the MOK: " DEFAULT_APPLIANCE ",\n"
    "and the AArch64 one beside it on a stick with the AArch64 loader.\n"
    "--no-appliance leaves them off.\n"
    "\n"
    "--p3-plain drops the LUKS layer on p3 (Section 3). The stick then has no\n"
    "on-stick private key and so no signing appliance, and the loader asks for\n"
    "no passphrase; --key-out is required, because the key would otherwise have\n"
    "nowhere to live. p4 stays encrypted either way.\n"
    "\n"
    "Every partition but p4 carries the stick's identity record (Section\n"
    "3.1), one random install ID for the whole stick: p1 in its boot sector,\n"
    "p2 in /.falcon, p3 in a LUKS2 `falcon` token (or /.falcon when plain).\n"
    "p1 is formatted with room in its reserved sectors for BIOS stage 3 and\n"
    "the next-boot marker (Section 3.3), sized from --stage3: twice its size,\n"
    "at least 1 MiB. `mkstick bios` puts the BIOS stages on afterwards.\n"
    "\n"
    "A target that already carries an MBR or GPT partition table is refused\n"
    "without --force.\n"
    "\n"
    "--p2-fs takes exfat or fat32; --p3-fs takes ext4, fat32, btrfs or xfs.\n"
    "A FAT shelf keeps no file modes: mount it with umask=0077 on a host, as\n"
    "mkstick does, or the MOK key is readable by every user there. xfs needs\n"
    "a p3 of 320M or more (mkfs.xfs makes none under 300 MB, and LUKS2 takes\n"
    "16 MiB).\n"
    "\n"
    "Needs root (loop devices, device-mapper, mount).\n",
    create_run
};
