/* A SIGPROF sampler: the handler walks frame pointers into a ring that one Blood thread drains. */
#define _GNU_SOURCE
#define _DARWIN_C_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/ucontext.h>
#define SAMPLER_CLOCK CLOCK_UPTIME_RAW
#elif defined(__linux__)
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <ucontext.h>
#define SAMPLER_CLOCK CLOCK_MONOTONIC
#else
#error "maple_profiling supports Linux and macOS"
#endif

#if !defined(__aarch64__) && !defined(__x86_64__)
#error "maple_profiling supports arm64 and x86-64"
#endif

#define SLOTS 1024u
#define MAX_DEPTH 128u
#define HEADER 4u
#define MAX_STACK_BYTES (64ull << 20)

/* Exported by src/sampler.blood: the running Blood task's id. */
extern uint64_t maple_prof_task(void);

struct sample {
    _Atomic uint64_t ready; /* ring position + 1 once complete */
    uint64_t at_ns, task, caller, depth;
    uint64_t pcs[MAX_DEPTH];
};

static struct sample ring[SLOTS];
static _Atomic uint64_t head, tail, dropped;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int running;

static uint64_t clock_ns(clockid_t id) {
    struct timespec ts;
    if (clock_gettime(id, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Reads two words of stack. Code built without frame pointers leaves garbage in the register, so
 * Linux asks the kernel (EFAULT instead of a crash) and macOS stays inside the thread's stack. */
static int read_pair(uint64_t at, uint64_t top, uint64_t out[2]) {
#if defined(__APPLE__)
    if (at + 16 > top) return 0;
    out[0] = ((const uint64_t *)at)[0];
    out[1] = ((const uint64_t *)at)[1];
    return 1;
#else
    (void)top;
    struct iovec to = {out, 16}, from = {(void *)at, 16};
    return process_vm_readv(getpid(), &to, 1, &from, 1, 0) == 16;
#endif
}

static uint64_t code_address(uint64_t p) {
#if defined(__APPLE__) && defined(__aarch64__)
    return p & 0x00007fffffffffffull; /* arm64e return addresses are signed */
#else
    return p;
#endif
}

static void on_sigprof(int signo, siginfo_t *info, void *raw) {
    (void)signo;
    (void)info;
    int saved = errno;
    uint64_t at = atomic_load_explicit(&head, memory_order_relaxed);
    do {
        if (at - atomic_load_explicit(&tail, memory_order_acquire) >= SLOTS) {
            atomic_fetch_add_explicit(&dropped, 1, memory_order_relaxed);
            errno = saved;
            return;
        }
    } while (!atomic_compare_exchange_weak_explicit(&head, &at, at + 1, memory_order_acq_rel, memory_order_relaxed));

    const ucontext_t *context = raw;
    uint64_t pc, sp, fp, caller = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    pc = context->uc_mcontext->__ss.__pc;
    sp = context->uc_mcontext->__ss.__sp;
    fp = context->uc_mcontext->__ss.__fp;
    caller = code_address(context->uc_mcontext->__ss.__lr);
#elif defined(__APPLE__)
    pc = context->uc_mcontext->__ss.__rip;
    sp = context->uc_mcontext->__ss.__rsp;
    fp = context->uc_mcontext->__ss.__rbp;
#elif defined(__aarch64__)
    pc = context->uc_mcontext.pc;
    sp = context->uc_mcontext.sp;
    fp = context->uc_mcontext.regs[29];
    caller = context->uc_mcontext.regs[30];
#else
    pc = (uint64_t)context->uc_mcontext.gregs[REG_RIP];
    sp = (uint64_t)context->uc_mcontext.gregs[REG_RSP];
    fp = (uint64_t)context->uc_mcontext.gregs[REG_RBP];
#endif
#if defined(__APPLE__)
    uint64_t top = (uint64_t)pthread_get_stackaddr_np(pthread_self());
    if (sp >= top || top - sp > MAX_STACK_BYTES) top = 0;
#else
    uint64_t top = sp + MAX_STACK_BYTES;
#endif
    uint64_t pair[2];
#if defined(__x86_64__)
    if (sp % 8 == 0 && read_pair(sp, top, pair)) caller = pair[0];
#endif

    struct sample *s = &ring[at % SLOTS];
    s->at_ns = clock_ns(SAMPLER_CLOCK);
    s->task = maple_prof_task();
    s->caller = caller;
    uint64_t depth = 0;
    s->pcs[depth++] = pc;
    uint64_t low = sp;
    while (depth < MAX_DEPTH && fp >= low && fp < top && fp % 8 == 0 && read_pair(fp, top, pair)) {
        if (pair[1] == 0) break;
        s->pcs[depth++] = code_address(pair[1]);
        low = fp + 16;
        fp = pair[0];
    }
    s->depth = depth;
    atomic_store_explicit(&s->ready, at + 1, memory_order_release);
    errno = saved;
}

/* 0, or an errno: EBUSY when the process already profiles itself some other way. */
int32_t maple_prof_start(uint32_t hz) {
    struct sigaction before, action;
    if (hz == 0 || hz > 1000) return EINVAL;
    pthread_mutex_lock(&lock);
    int rc = running ? EBUSY : 0;
    if (rc == 0 && sigaction(SIGPROF, NULL, &before) != 0) rc = errno;
    /* Only the pointer counts: macOS keeps SA_SIGINFO of the program that started this one. */
    if (rc == 0 && before.sa_handler != SIG_DFL && before.sa_handler != SIG_IGN) rc = EBUSY;
    if (rc == 0) {
        memset(&action, 0, sizeof action);
        action.sa_sigaction = on_sigprof;
        action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
        sigfillset(&action.sa_mask);
        struct itimerval every;
        every.it_interval.tv_sec = hz == 1 ? 1 : 0;
        every.it_interval.tv_usec = hz == 1 ? 0 : (suseconds_t)(1000000 / hz);
        every.it_value = every.it_interval;
        if (sigaction(SIGPROF, &action, NULL) != 0 || setitimer(ITIMER_PROF, &every, NULL) != 0) rc = errno;
    }
    if (rc == 0) running = 1;
    pthread_mutex_unlock(&lock);
    return rc;
}

/* Leaves SIGPROF ignored, not default: one still on its way would end the process. */
void maple_prof_stop(void) {
    struct itimerval off;
    struct sigaction ignore;
    memset(&off, 0, sizeof off);
    memset(&ignore, 0, sizeof ignore);
    ignore.sa_handler = SIG_IGN;
    pthread_mutex_lock(&lock);
    if (running) {
        setitimer(ITIMER_PROF, &off, NULL);
        sigaction(SIGPROF, &ignore, NULL);
        running = 0;
        pthread_cond_broadcast(&changed);
    }
    pthread_mutex_unlock(&lock);
}

/* Waits up to `ms`, less when stopped. 1 while sampling. */
int32_t maple_prof_wait(uint32_t ms) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += (long)(ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) {
        until.tv_nsec -= 1000000000;
        until.tv_sec += 1;
    }
    pthread_mutex_lock(&lock);
    while (running && pthread_cond_timedwait(&changed, &lock, &until) == 0) {
    }
    int32_t on = running;
    pthread_mutex_unlock(&lock);
    return on;
}

/* Copies the oldest sample as [at_ns, task, caller, depth, pc...]; 0 when there is none. */
uint64_t maple_prof_read(uint64_t *out, size_t cap) {
    uint64_t at = atomic_load_explicit(&tail, memory_order_relaxed);
    struct sample *s = &ring[at % SLOTS];
    if (cap < HEADER + MAX_DEPTH || atomic_load_explicit(&s->ready, memory_order_acquire) != at + 1) return 0;
    out[0] = s->at_ns;
    out[1] = s->task;
    out[2] = s->caller;
    out[3] = s->depth;
    memcpy(out + HEADER, s->pcs, s->depth * sizeof(uint64_t));
    uint64_t words = HEADER + s->depth;
    atomic_store_explicit(&tail, at + 1, memory_order_release);
    return words;
}

uint64_t maple_prof_dropped(void) { return atomic_exchange_explicit(&dropped, 0, memory_order_relaxed); }

uint64_t maple_prof_cpu_ns(void) { return clock_ns(CLOCK_PROCESS_CPUTIME_ID); }

#if defined(__linux__)
/* `dladdr` only knows exported names, so the program's own come from its `.symtab`. */
struct symbol { uint64_t start, size; const char *name; };
static struct symbol *symbols;
static size_t symbol_count;
static uint64_t load_bias, image_start = UINT64_MAX, image_end;

static int by_start(const void *a, const void *b) {
    uint64_t x = ((const struct symbol *)a)->start, y = ((const struct symbol *)b)->start;
    return x < y ? -1 : x > y;
}

static int first_object(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    load_bias = info->dlpi_addr;
    for (size_t i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *part = &info->dlpi_phdr[i];
        if (part->p_type != PT_LOAD) continue;
        uint64_t start = load_bias + part->p_vaddr;
        if (start < image_start) image_start = start;
        if (start + part->p_memsz > image_end) image_end = start + part->p_memsz;
    }
    return 1;
}

static int inside(uint64_t off, uint64_t len, uint64_t size) { return off <= size && len <= size - off; }

/* The mapping stays: symbol names point into it. */
static void load_symbols(void) {
    dl_iterate_phdr(first_object, NULL);
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    const uint8_t *file = MAP_FAILED;
    if (fstat(fd, &st) == 0 && st.st_size > (off_t)sizeof(Elf64_Ehdr)) file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) return;
    uint64_t size = (uint64_t)st.st_size;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) return;
    if (eh->e_shoff % 8 != 0 || !inside(eh->e_shoff, (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr), size)) return;
    const Elf64_Shdr *sections = (const Elf64_Shdr *)(file + eh->e_shoff);
    for (size_t i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *table = &sections[i];
        if (table->sh_type != SHT_SYMTAB || table->sh_link >= eh->e_shnum) continue;
        const Elf64_Shdr *names = &sections[table->sh_link];
        if (table->sh_offset % 8 != 0 || !inside(table->sh_offset, table->sh_size, size)) return;
        if (names->sh_size == 0 || !inside(names->sh_offset, names->sh_size, size)) return;
        const Elf64_Sym *all = (const Elf64_Sym *)(file + table->sh_offset);
        const char *text = (const char *)(file + names->sh_offset);
        size_t n = table->sh_size / sizeof(Elf64_Sym);
        if (text[names->sh_size - 1] != 0) return;
        symbols = malloc(n * sizeof *symbols);
        if (symbols == NULL) return;
        for (size_t k = 0; k < n; k++) {
            if (ELF64_ST_TYPE(all[k].st_info) != STT_FUNC || all[k].st_shndx == SHN_UNDEF || all[k].st_name >= names->sh_size) continue;
            symbols[symbol_count++] = (struct symbol){all[k].st_value + load_bias, all[k].st_size, text + all[k].st_name};
        }
        qsort(symbols, symbol_count, sizeof *symbols, by_start);
        return;
    }
}

static const struct symbol *find_symbol(uint64_t address) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, load_symbols);
    if (address < image_start || address >= image_end) return NULL;
    size_t low = 0, high = symbol_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (symbols[mid].start <= address) low = mid + 1; else high = mid;
    }
    if (low == 0) return NULL;
    const struct symbol *s = &symbols[low - 1];
    return s->size != 0 && address - s->start >= s->size ? NULL : s;
}
#endif

static void copy_text(uint8_t *out, size_t cap, const char *text) {
    size_t n = text == NULL ? 0 : strlen(text);
    if (cap == 0) return;
    if (n > cap - 1) n = cap - 1;
    if (n > 0) memcpy(out, text, n);
    out[n] = 0;
}

/* Fills the function's name, its file, and [function start, file base, keeps a frame]; empty or 0
 * when unknown. */
void maple_prof_resolve(uint64_t address, uint8_t *name, size_t name_cap, uint8_t *file, size_t file_cap, uint64_t *out, size_t out_cap) {
    if (out_cap < 3) return;
    Dl_info info;
    memset(&info, 0, sizeof info);
    int known = dladdr((const void *)address, &info);
    const char *found = known ? info.dli_sname : NULL;
    out[0] = known ? (uint64_t)info.dli_saddr : 0;
    out[1] = known ? (uint64_t)info.dli_fbase : 0;
    out[2] = 0;
#if defined(__linux__)
    const struct symbol *own = find_symbol(address);
    if (own != NULL) {
        found = own->name;
        out[0] = own->start;
    }
#endif
#if defined(__x86_64__)
    if (found != NULL && out[0] != 0) {
        const uint8_t *code = (const uint8_t *)out[0];
        static const uint8_t endbr64[4] = {0xf3, 0x0f, 0x1e, 0xfa};
        size_t skip = memcmp(code, endbr64, 4) == 0 ? 4 : 0;
        out[2] = code[skip] == 0x55 && address > out[0] + skip; /* past `push rbp` */
    }
#endif
    copy_text(name, name_cap, found);
    copy_text(file, file_cap, known ? info.dli_fname : NULL);
}
