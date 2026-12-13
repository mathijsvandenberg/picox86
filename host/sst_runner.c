/*
 * sst_runner.c - runs the SingleStepTests 8088 suite against cpu/i8086.c.
 *
 *   sst_runner [options] <dir|file>...
 *
 * A directory runs every *.json.gz / *.json in it (sorted by name) and uses
 * the metadata.json found there for the undefined-flag masks. Files may be
 * gzipped or plain JSON. Test data: https://github.com/SingleStepTests/8088
 * (and tests/fetch_186.py for 80186 vectors derived from the 80286 suite).
 *
 * Options:
 *   --cpu 186    run as an 80186 (default: 8088)
 *   -m FILE      metadata.json to use (default: the one next to the tests)
 *   -n N         print at most N failing tests per file (default 3)
 *   --only LIST  comma-separated file-name prefixes, e.g. --only 00,80.,F6.3
 *   --strict     count unimplemented opcodes as failures (exit code 1)
 *   --stop       stop after the first file with failures
 *
 * Exit code: 0 when no test failed, 1 otherwise, 2 on usage/IO errors.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "i8086.h"
#include "gunzip.h"
#include "json.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

/* ---- test data ------------------------------------------------------------ */

#define NREGS   14
#define MAXRAM  4096
#define MAXBYTES 32

/* Our register order: r[0..7], s[0..3], ip, flags */
static const char *const reg_names[NREGS] = {
    "ax", "cx", "dx", "bx", "sp", "bp", "si", "di",
    "es", "cs", "ss", "ds", "ip", "flags"};

typedef struct {
    uint32_t addr;
    uint8_t val;
} ramval_t;

typedef struct {
    char name[160];
    int idx;
    uint8_t bytes[MAXBYTES];
    int nbytes;
    uint16_t init[NREGS];
    uint16_t fin[NREGS];
    uint8_t fin_has[NREGS];
    ramval_t init_ram[MAXRAM];
    int n_init_ram;
    ramval_t fin_ram[MAXRAM];
    int n_fin_ram;
} test_t;

static int reg_index(const char *name)
{
    int i;
    for (i = 0; i < NREGS; i++)
        if (!strcmp(name, reg_names[i]))
            return i;
    return -1;
}

static void parse_ram(json_t *j, ramval_t *list, int *n)
{
    *n = 0;
    if (json_arr_begin(j))
        return;
    while (json_arr_next(j)) {
        long long addr = 0, val = 0;
        if (json_arr_begin(j))
            return;
        if (json_arr_next(j))
            addr = json_int(j);
        if (json_arr_next(j))
            val = json_int(j);
        while (json_arr_next(j))
            json_skip(j);
        if (*n < MAXRAM) {
            list[*n].addr = (uint32_t)addr & 0xFFFFFu;
            list[*n].val = (uint8_t)val;
            (*n)++;
        }
    }
}

static void parse_state(json_t *j, test_t *t, int is_final)
{
    char key[32];
    if (json_obj_begin(j))
        return;
    while (json_obj_next(j, key, sizeof key)) {
        if (!strcmp(key, "regs")) {
            char rk[16];
            if (json_obj_begin(j))
                return;
            while (json_obj_next(j, rk, sizeof rk)) {
                int r = reg_index(rk);
                uint16_t v = (uint16_t)json_int(j);
                if (r < 0)
                    continue;
                if (is_final) {
                    t->fin[r] = v;
                    t->fin_has[r] = 1;
                } else {
                    t->init[r] = v;
                }
            }
        } else if (!strcmp(key, "ram")) {
            if (is_final)
                parse_ram(j, t->fin_ram, &t->n_fin_ram);
            else
                parse_ram(j, t->init_ram, &t->n_init_ram);
        } else {
            json_skip(j); /* "queue": prefetch state, not modelled */
        }
    }
}

static int parse_test(json_t *j, test_t *t)
{
    char key[32];

    t->name[0] = 0;
    t->idx = -1;
    t->nbytes = 0;
    t->n_init_ram = t->n_fin_ram = 0;
    memset(t->init, 0, sizeof t->init);
    memset(t->fin_has, 0, sizeof t->fin_has);
    if (json_obj_begin(j))
        return -1;
    while (json_obj_next(j, key, sizeof key)) {
        if (!strcmp(key, "name")) {
            json_str(j, t->name, sizeof t->name);
        } else if (!strcmp(key, "bytes")) {
            if (json_arr_begin(j))
                break;
            while (json_arr_next(j)) {
                uint8_t b = (uint8_t)json_int(j);
                if (t->nbytes < MAXBYTES)
                    t->bytes[t->nbytes++] = b;
            }
        } else if (!strcmp(key, "initial")) {
            parse_state(j, t, 0);
        } else if (!strcmp(key, "final")) {
            parse_state(j, t, 1);
        } else if (!strcmp(key, "idx")) {
            t->idx = (int)json_int(j);
        } else {
            json_skip(j); /* "cycles", "hash" */
        }
    }
    return j->err ? -1 : 0;
}

/* ---- metadata.json: undefined-flag masks ---------------------------------- */

typedef struct {
    uint8_t present;
    uint16_t mask;
    char status[16];
} meta_t;

static meta_t meta_op[256];
static meta_t meta_reg[256][8];
static uint8_t meta_has_reg[256];
static int meta_loaded;

static void parse_meta_entry(json_t *j, int op, int reg)
{
    char key[32];
    meta_t *e = reg < 0 ? &meta_op[op] : &meta_reg[op][reg];

    e->present = 1;
    e->mask = 0xFFFF;
    strcpy(e->status, "normal");
    if (json_obj_begin(j))
        return;
    while (json_obj_next(j, key, sizeof key)) {
        if (!strcmp(key, "status")) {
            json_str(j, e->status, sizeof e->status);
        } else if (!strcmp(key, "flags-mask")) {
            e->mask = (uint16_t)json_int(j);
        } else if (!strcmp(key, "reg") && reg < 0) {
            char rk[8];
            meta_has_reg[op] = 1;
            if (json_obj_begin(j))
                return;
            while (json_obj_next(j, rk, sizeof rk)) {
                int r = atoi(rk);
                if (r >= 0 && r < 8)
                    parse_meta_entry(j, op, r);
                else
                    json_skip(j);
            }
        } else {
            json_skip(j); /* "flags" (string form of the mask) */
        }
    }
}

static int is_prefix(uint8_t b)
{
    return b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E ||
           b == 0xF0 || b == 0xF1 || b == 0xF2 || b == 0xF3;
}

static uint16_t flags_mask_for(const test_t *t)
{
    int i = 0;
    uint8_t op;

    while (i < t->nbytes && is_prefix(t->bytes[i]))
        i++;
    if (i >= t->nbytes)
        return 0xFFFF;
    op = t->bytes[i];
    if (meta_has_reg[op] && i + 1 < t->nbytes) {
        const meta_t *e = &meta_reg[op][(t->bytes[i + 1] >> 3) & 7];
        if (e->present)
            return e->mask;
    }
    return meta_op[op].present ? meta_op[op].mask : 0xFFFF;
}

/* ---- files ---------------------------------------------------------------- */

static int ends_with(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

/* Reads a whole file; gunzips it when the name ends in .gz. NUL-terminated. */
static char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *raw;
    size_t n = 0, cap = 1 << 20, got;

    if (!f)
        return NULL;
    raw = malloc(cap + 1);
    while (raw && (got = fread(raw + n, 1, cap - n, f)) > 0) {
        n += got;
        if (n == cap) {
            uint8_t *p = realloc(raw, cap * 2 + 1);
            if (!p) {
                free(raw);
                raw = NULL;
                break;
            }
            raw = p;
            cap *= 2;
        }
    }
    fclose(f);
    if (!raw)
        return NULL;
    if (ends_with(path, ".gz")) {
        uint8_t *out;
        size_t outlen;
        int err = gunzip(raw, n, &out, &outlen);
        free(raw);
        if (err) {
            fprintf(stderr, "%s: gunzip failed (%d)\n", path, err);
            return NULL;
        }
        *len = outlen;
        return (char *)out;
    }
    raw[n] = 0;
    *len = n;
    return (char *)raw;
}

static int load_meta(const char *path)
{
    size_t len;
    char *buf = load_file(path, &len);
    json_t j;
    char key[32];

    if (!buf)
        return -1;
    memset(meta_op, 0, sizeof meta_op);
    memset(meta_reg, 0, sizeof meta_reg);
    memset(meta_has_reg, 0, sizeof meta_has_reg);
    json_init(&j, buf, len);
    if (json_obj_begin(&j) == 0) {
        while (json_obj_next(&j, key, sizeof key)) {
            if (!strcmp(key, "opcodes")) {
                char hex[8];
                if (json_obj_begin(&j))
                    break;
                while (json_obj_next(&j, hex, sizeof hex)) {
                    long op = strtol(hex, NULL, 16);
                    if (op >= 0 && op < 256)
                        parse_meta_entry(&j, (int)op, -1);
                    else
                        json_skip(&j);
                }
            } else {
                json_skip(&j);
            }
        }
    }
    free(buf);
    if (j.err) {
        fprintf(stderr, "%s: JSON error\n", path);
        return -1;
    }
    meta_loaded = 1;
    return 0;
}

static int is_dir(const char *path)
{
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static int is_test_file(const char *name)
{
    return (ends_with(name, ".json.gz") || ends_with(name, ".json")) &&
           strcmp(name, "metadata.json") != 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

typedef struct {
    char **names;
    int n, cap;
} namelist_t;

static void add_name(namelist_t *l, const char *name)
{
    size_t len = strlen(name) + 1;
    if (!is_test_file(name))
        return;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->names = realloc(l->names, (size_t)l->cap * sizeof *l->names);
    }
    l->names[l->n] = malloc(len);
    memcpy(l->names[l->n++], name, len);
}

/* Returns a sorted, malloc'd list of test file names in dir. */
static char **list_dir(const char *dir, int *count)
{
    namelist_t l = {NULL, 0, 0};
#ifdef _WIN32
    char pattern[1024];
    WIN32_FIND_DATAA fd;
    HANDLE h;

    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do
            add_name(&l, fd.cFileName);
        while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR *d = opendir(dir);
    struct dirent *de;

    while (d && (de = readdir(d)) != NULL)
        add_name(&l, de->d_name);
    if (d)
        closedir(d);
#endif
    if (l.n)
        qsort(l.names, (size_t)l.n, sizeof *l.names, cmp_str);
    *count = l.n;
    return l.names;
}

/* ---- the bus the CPU sees during a test ----------------------------------- */

#define MEMSIZE 0x100000u
#define WLOG_MAX (1 << 16)

static uint8_t mem[MEMSIZE];
static int16_t init_at[MEMSIZE]; /* initial value per address, -1 = not listed */
static int16_t fin_at[MEMSIZE];  /* expected final value, -1 = not listed */
static uint32_t wlog[WLOG_MAX];  /* every address the CPU wrote */
static int nwlog;

static uint8_t t_mem_rd(void *ctx, uint32_t a)
{
    (void)ctx;
    return mem[a];
}

static void t_mem_wr(void *ctx, uint32_t a, uint8_t v)
{
    (void)ctx;
    mem[a] = v;
    if (nwlog < WLOG_MAX)
        wlog[nwlog++] = a;
}

/* The suite was recorded with IN returning FF/FFFF. */
static uint8_t t_io_rd(void *ctx, uint16_t port)
{
    (void)ctx;
    (void)port;
    return 0xFF;
}

static void t_io_wr(void *ctx, uint16_t port, uint8_t v)
{
    (void)ctx;
    (void)port;
    (void)v;
}

static i8086_bus_t bus;
static i8086_t cpu;
static int opt_model = I8086_MODEL_8088;

static void bus_setup(void)
{
    unsigned p;
    for (p = 0; p < I8086_PAGES; p++) {
        bus.rd[p] = mem + p * I8086_PAGE_SIZE; /* reads: fast path */
        bus.wr[p] = NULL;                      /* writes: slow path, so they get logged */
    }
    bus.mem_rd_slow = t_mem_rd;
    bus.mem_wr_slow = t_mem_wr;
    bus.io_rd = t_io_rd;
    bus.io_wr = t_io_wr;
    i8086_init(&cpu, &bus);
    memset(init_at, 0xFF, sizeof init_at);
    memset(fin_at, 0xFF, sizeof fin_at);
}

static void regs_to_cpu(const uint16_t *v)
{
    int i;
    for (i = 0; i < 8; i++) cpu.r[i] = v[i];
    for (i = 0; i < 4; i++) cpu.s[i] = v[8 + i];
    cpu.ip = v[12];
    cpu.flags = v[13];
}

static void regs_from_cpu(uint16_t *v)
{
    int i;
    for (i = 0; i < 8; i++) v[i] = cpu.r[i];
    for (i = 0; i < 4; i++) v[8 + i] = cpu.s[i];
    v[12] = cpu.ip;
    v[13] = cpu.flags;
}

/* ---- running one test ----------------------------------------------------- */

enum { T_PASS, T_FAIL, T_UNIMPL };

static void print_flag_names(uint16_t bits)
{
    static const struct { uint16_t bit; const char *name; } fl[] = {
        {F_OF, "OF"}, {F_DF, "DF"}, {F_IF, "IF"}, {F_TF, "TF"}, {F_SF, "SF"},
        {F_ZF, "ZF"}, {F_AF, "AF"}, {F_PF, "PF"}, {F_CF, "CF"}};
    size_t i;
    for (i = 0; i < sizeof fl / sizeof fl[0]; i++)
        if (bits & fl[i].bit)
            printf(" %s", fl[i].name);
}

static void print_failure(const test_t *t, const uint16_t *exp, const uint16_t *act, uint16_t mask)
{
    int i;

    printf("    FAIL idx %d  \"%s\"\n      bytes:", t->idx, t->name);
    for (i = 0; i < t->nbytes; i++)
        printf(" %02X", t->bytes[i]);
    printf("\n      init: ");
    for (i = 0; i < NREGS; i++)
        printf("%s=%04X%s", reg_names[i], t->init[i], i == 7 ? "\n            " : " ");
    printf("\n");
    for (i = 0; i < NREGS; i++) {
        uint16_t m = (i == NREGS - 1) ? mask : 0xFFFF;
        if ((exp[i] ^ act[i]) & m) {
            printf("      %-5s expected %04X  got %04X", reg_names[i], exp[i], act[i]);
            if (i == NREGS - 1) {
                printf("  (mask %04X, differs:", mask);
                print_flag_names((uint16_t)((exp[i] ^ act[i]) & m));
                printf(")");
            }
            printf("\n");
        }
    }
    for (i = 0; i < t->n_fin_ram; i++) {
        const ramval_t *r = &t->fin_ram[i];
        if (mem[r->addr] != r->val)
            printf("      [%05X] expected %02X  got %02X\n", (unsigned)r->addr, r->val, mem[r->addr]);
    }
    for (i = 0; i < nwlog; i++) {
        uint32_t a = wlog[i];
        if (fin_at[a] < 0 && (init_at[a] < 0 || mem[a] != (uint8_t)init_at[a]))
            printf("      [%05X] unexpected write: %02X\n", (unsigned)a, mem[a]);
    }
}

static int run_test(const test_t *t, int print)
{
    uint16_t exp[NREGS], act[NREGS], mask;
    int i, r, fail = 0;

    for (i = 0; i < t->n_init_ram; i++) {
        mem[t->init_ram[i].addr] = t->init_ram[i].val;
        init_at[t->init_ram[i].addr] = t->init_ram[i].val;
    }
    for (i = 0; i < t->n_fin_ram; i++)
        fin_at[t->fin_ram[i].addr] = t->fin_ram[i].val;
    nwlog = 0;

    regs_to_cpu(t->init);
    cpu.model = (uint8_t)opt_model;
    cpu.halted = 0;
    cpu.irq_pending = 0;
    cpu.irq_shadow = 0;
    r = i8086_step(&cpu);

    if (r == I8086_UNIMPLEMENTED) {
        fail = -1;
    } else {
        mask = flags_mask_for(t);
        for (i = 0; i < NREGS; i++)
            exp[i] = t->fin_has[i] ? t->fin[i] : t->init[i];
        regs_from_cpu(act);
        for (i = 0; i < NREGS; i++)
            if ((exp[i] ^ act[i]) & ((i == NREGS - 1) ? mask : 0xFFFF))
                fail = 1;
        for (i = 0; i < t->n_fin_ram; i++)
            if (mem[t->fin_ram[i].addr] != t->fin_ram[i].val)
                fail = 1;
        for (i = 0; i < nwlog; i++) {
            uint32_t a = wlog[i];
            if (fin_at[a] < 0 && (init_at[a] < 0 || mem[a] != (uint8_t)init_at[a]))
                fail = 1; /* wrote where the real CPU did not change memory */
        }
        if (fail && print)
            print_failure(t, exp, act, mask);
    }

    /* Clean up so the next test starts from zeroed memory. */
    for (i = 0; i < t->n_init_ram; i++) {
        mem[t->init_ram[i].addr] = 0;
        init_at[t->init_ram[i].addr] = -1;
    }
    for (i = 0; i < t->n_fin_ram; i++)
        fin_at[t->fin_ram[i].addr] = -1;
    for (i = 0; i < nwlog; i++)
        mem[wlog[i]] = 0;

    return fail < 0 ? T_UNIMPL : fail ? T_FAIL : T_PASS;
}

/* ---- running a file ------------------------------------------------------- */

static int opt_max_print = 3, opt_strict = 0, opt_stop = 0;
static const char *opt_only = NULL;
static long total_pass, total_fail;
static int files_ok, files_fail, files_unimpl, files_error;
static test_t test; /* large: keep it off the stack */

static int wanted(const char *name)
{
    const char *p = opt_only;
    if (!p)
        return 1;
    while (*p) {
        size_t n = strcspn(p, ",");
        if (n && !strncmp(name, p, n))
            return 1;
        p += n;
        if (*p == ',')
            p++;
    }
    return 0;
}

/* Returns 1 if the file had failures. */
static int run_file(const char *path, const char *label)
{
    size_t len;
    char *buf = load_file(path, &len);
    json_t j;
    long pass = 0, fail = 0, total = 0;
    int unimpl = 0, printed = 0;

    if (!buf) {
        printf("%-14s  cannot read\n", label);
        files_error++;
        return 1;
    }
    json_init(&j, buf, len);
    if (json_arr_begin(&j) == 0) {
        while (json_arr_next(&j)) {
            int r;
            if (parse_test(&j, &test))
                break;
            r = run_test(&test, printed < opt_max_print);
            total++;
            if (r == T_UNIMPL) {
                unimpl = 1;
                break;
            }
            if (r == T_PASS) {
                pass++;
            } else {
                fail++;
                printed++;
            }
        }
    }
    free(buf);

    if (j.err) {
        printf("%-14s  JSON error after %ld tests\n", label, total);
        files_error++;
        return 1;
    }
    total_pass += pass;
    total_fail += fail;
    if (unimpl) {
        printf("%-14s  unimplemented (opcode %02X)\n", label, cpu.last_op);
        files_unimpl++;
        return opt_strict;
    }
    printf("%-14s %6ld/%-6ld %s\n", label, pass, pass + fail, fail ? "FAIL" : "ok");
    fflush(stdout);
    if (fail)
        files_fail++;
    else
        files_ok++;
    return fail != 0;
}

static void try_meta_next_to(const char *path, int is_directory)
{
    static int tried;
    char mpath[1024];
    if (meta_loaded || tried)
        return;
    tried = 1;
    if (is_directory) {
        snprintf(mpath, sizeof mpath, "%s/metadata.json", path);
    } else {
        const char *slash = strrchr(path, '/');
        const char *bslash = strrchr(path, '\\');
        size_t dirlen;
        if (bslash && (!slash || bslash > slash))
            slash = bslash;
        dirlen = slash ? (size_t)(slash - path) : 0;
        snprintf(mpath, sizeof mpath, "%.*s%smetadata.json", (int)dirlen, path, dirlen ? "/" : "");
    }
    if (load_meta(mpath) != 0)
        fprintf(stderr, "warning: no metadata.json loaded; undefined flags are compared too\n");
}

static void usage(void)
{
    fprintf(stderr,
            "usage: sst_runner [--cpu 8088|186] [-m metadata.json] [-n N] [--only LIST] [--strict] [--stop] <dir|file>...\n");
}

int main(int argc, char **argv)
{
    int i, any_fail = 0, npaths = 0;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-m") && i + 1 < argc) {
            if (load_meta(argv[++i]))
                return 2;
        } else if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            opt_max_print = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--only") && i + 1 < argc) {
            opt_only = argv[++i];
        } else if (!strcmp(argv[i], "--cpu") && i + 1 < argc) {
            i++;
            if (!strcmp(argv[i], "186") || !strcmp(argv[i], "80186") || !strcmp(argv[i], "188"))
                opt_model = I8086_MODEL_80186;
            else if (!strcmp(argv[i], "8088") || !strcmp(argv[i], "8086"))
                opt_model = I8086_MODEL_8088;
            else
                usage();
        } else if (!strcmp(argv[i], "--strict")) {
            opt_strict = 1;
        } else if (!strcmp(argv[i], "--stop")) {
            opt_stop = 1;
        } else if (argv[i][0] == '-') {
            usage();
            return 2;
        } else {
            npaths++;
        }
    }
    if (!npaths) {
        usage();
        return 2;
    }

    bus_setup();
    for (i = 1; i < argc && !(opt_stop && any_fail); i++) {
        const char *path = argv[i];
        if (!strcmp(path, "-m") || !strcmp(path, "-n") || !strcmp(path, "--only") ||
            !strcmp(path, "--cpu")) {
            i++;
            continue;
        }
        if (path[0] == '-')
            continue;
        if (is_dir(path)) {
            int n, k;
            char **names = list_dir(path, &n);
            try_meta_next_to(path, 1);
            if (!n)
                fprintf(stderr, "%s: no *.json.gz or *.json test files\n", path);
            for (k = 0; k < n; k++) {
                if (!(opt_stop && any_fail) && wanted(names[k])) {
                    char full[1024];
                    snprintf(full, sizeof full, "%s/%s", path, names[k]);
                    any_fail |= run_file(full, names[k]);
                }
                free(names[k]);
            }
            free(names);
        } else {
            const char *base = strrchr(path, '/');
            const char *bbase = strrchr(path, '\\');
            if (bbase && (!base || bbase > base))
                base = bbase;
            try_meta_next_to(path, 0);
            any_fail |= run_file(path, base ? base + 1 : path);
        }
    }

    printf("\nfiles: %d ok, %d failing, %d unimplemented, %d unreadable\n",
           files_ok, files_fail, files_unimpl, files_error);
    printf("tests: %ld passed, %ld failed\n", total_pass, total_fail);
    return (any_fail || files_error) ? 1 : 0;
}
