/* chrome-dwrite-locate: find the places libchrome-dwrite.so hooks in a Google Chrome
 * binary (stripped, no symbols) and print them as a config file.
 *
 *   chrome-dwrite-locate /opt/google/chrome/chrome > /var/lib/google-chrome-dwrite/<build-id>.conf
 *
 * Everything is found from anchors that survive rebuilds, then checked against
 * the struct layout the hooks were written for (Skia/Chrome 158). On a mismatch it
 * exits nonzero and prints why, so nothing is hooked blind.
 *
 *  Skia  SkFontationsScalerContext vtable: the function holding the
 *        SK_ABORT("Bad format") in SkTypeface_fontations.cpp is generateImage, slot 3
 *        of a 7-slot vtable (dtor, dtor, generateMetrics, generateImage, generatePath,
 *        generateDrawable, generateFontMetrics); generatePath (slot 4) is hooked for fake
 *        bold, generateFontMetrics (slot 6) for DirectWrite's line metrics.
 *        SkTypeface_Fontations vtable: the function that stores the scaler vtable
 *        pointer (the scaler's constructor, inlined into onCreateScalerContext*) sits
 *        in slot 7 or 8 of a 34-slot vtable; slot 9 is onFilterRec, slot 13 onOpenStream.
 *  Blink FontMetrics::AscentDescentWithHacks (next to the 'VDMX' table lookup):
 *        the Linux-only "borrow 1px of ascent for the descent" block,
 *        `ucomiss ascent, 1.0; jb out; addss descent, 1.0; ...; addss ascent, -1.0`.
 *        Its jb becomes a jmp, so the block never runs (as on Windows).
 *  GTK   gtk::GtkUiPlatformWayland vtable (its SetGtkWidgetTransientFor logs
 *        "set_transient_for_exported not supported in GTK version "), slot 8 =
 *        IncludeFontScaleInDeviceScale, which must be a bare `return true`.
 *  UA    embedder_support::GetUserAgentMetadata (calls the function that logs "Ignored
 *        invalid value for flag --") and blink::NavigatorBase::platform() (a StringImpl
 *        "Linux x86_64" built from immediates): their Linux platform strings, rewritten
 *        to Windows ones by the hook only when Chrome runs with a Windows --user-agent.
 */
#include <elf.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t *img;
static size_t img_size;
static const Elf64_Ehdr *eh;
static const Elf64_Phdr *ph;
static uint64_t text_va, text_end;   /* .text */
static uint64_t ro_va, ro_end;       /* .rodata */

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "chrome-dwrite-locate: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(1);
}

static void warn(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "chrome-dwrite-locate: warning: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* virtual address -> pointer into the file (NULL if not file-backed) */
static const uint8_t *at(uint64_t va, size_t n) {
    for (int i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *p = &ph[i];
        if (p->p_type == PT_LOAD && va >= p->p_vaddr && va + n <= p->p_vaddr + p->p_filesz)
            return img + p->p_offset + (va - p->p_vaddr);
    }
    return NULL;
}

static int in_text(uint64_t va) { return va >= text_va && va < text_end; }

/* ---- relocations: pointer slots (vtables) ------------------------------------ */

typedef struct { uint64_t where, value; } slot;
static slot *slots;          /* sorted by where */
static size_t nslots;
static uint64_t *fnstarts;   /* sorted unique values that point into .text */
static size_t nfn;

static int cmp_where(const void *a, const void *b) {
    uint64_t x = ((const slot *)a)->where, y = ((const slot *)b)->where;
    return x < y ? -1 : x > y;
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void add_slot(uint64_t where, uint64_t value) {
    static size_t cap;
    if (nslots == cap) {
        cap = cap ? cap * 2 : 1 << 20;
        slots = realloc(slots, cap * sizeof *slots);
        if (!slots) die("out of memory");
    }
    slots[nslots].where = where;
    slots[nslots].value = value;
    nslots++;
}

static void load_relocs(void) {
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(img + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type == SHT_RELA) {
            const Elf64_Rela *r = (const Elf64_Rela *)(img + sh[i].sh_offset);
            size_t n = sh[i].sh_size / sizeof *r;
            for (size_t k = 0; k < n; k++)
                if (ELF64_R_TYPE(r[k].r_info) == R_X86_64_RELATIVE)
                    add_slot(r[k].r_offset, (uint64_t)r[k].r_addend);
        } else if (sh[i].sh_type == SHT_RELR) {
            /* packed relative relocations: the addend is stored in place */
            const uint64_t *r = (const uint64_t *)(img + sh[i].sh_offset);
            size_t n = sh[i].sh_size / 8;
            uint64_t base = 0;
            for (size_t k = 0; k < n; k++) {
                uint64_t e = r[k];
                if (!(e & 1)) {
                    const uint8_t *p = at(e, 8);
                    if (p) add_slot(e, *(const uint64_t *)p);
                    base = e + 8;
                } else {
                    for (int b = 0; b < 63; b++)
                        if (e >> (b + 1) & 1) {
                            uint64_t w = base + 8 * (uint64_t)b;
                            const uint8_t *p = at(w, 8);
                            if (p) add_slot(w, *(const uint64_t *)p);
                        }
                    base += 63 * 8;
                }
            }
        }
    }
    if (!nslots) die("no relative relocations found");
    qsort(slots, nslots, sizeof *slots, cmp_where);
    fnstarts = malloc(nslots * sizeof *fnstarts);
    for (size_t i = 0; i < nslots; i++)
        if (in_text(slots[i].value)) fnstarts[nfn++] = slots[i].value;
    qsort(fnstarts, nfn, sizeof *fnstarts, cmp_u64);
    size_t u = 0;
    for (size_t i = 0; i < nfn; i++)
        if (!u || fnstarts[u - 1] != fnstarts[i]) fnstarts[u++] = fnstarts[i];
    nfn = u;
}

static long slot_index(uint64_t where) {
    size_t lo = 0, hi = nslots;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (slots[m].where < where) lo = m + 1; else hi = m;
    }
    return lo < nslots && slots[lo].where == where ? (long)lo : -1;
}

/* pointer stored at va (relocated value), 0 if none */
static uint64_t ptr_at(uint64_t va) {
    long i = slot_index(va);
    return i < 0 ? 0 : slots[i].value;
}

/* the start of the function containing addr: the nearest address-taken function
 * at or below it (the functions we look for are all virtual, so address-taken) */
static uint64_t fn_start(uint64_t addr) {
    size_t lo = 0, hi = nfn;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (fnstarts[m] <= addr) lo = m + 1; else hi = m;
    }
    return lo ? fnstarts[lo - 1] : 0;
}

/* vtable address point of the vtable holding the slot at `where`: vtable entries are
 * consecutive text pointers preceded by offset-to-top and RTTI (both 0 here, -fno-rtti) */
static uint64_t vtable_start(uint64_t where) {
    while (in_text(ptr_at(where - 8))) where -= 8;
    return where;
}
static int vtable_len(uint64_t vt) {
    int n = 0;
    while (in_text(ptr_at(vt + 8 * (uint64_t)n))) n++;
    return n;
}

/* every slot holding `fn` */
static size_t slots_holding(uint64_t fn, uint64_t *out, size_t max) {
    size_t n = 0;
    for (size_t i = 0; i < nslots; i++)
        if (slots[i].value == fn && n < max) out[n++] = slots[i].where;
    return n;
}

/* ---- code scanning --------------------------------------------------------- */

/* all `lea r64, [rip+disp32]` in .text whose target is `target` */
static size_t lea_refs(uint64_t target, uint64_t *out, size_t max) {
    const uint8_t *t = at(text_va, text_end - text_va);
    size_t len = text_end - text_va, n = 0;
    for (size_t i = 0; i + 7 <= len; i++) {
        if ((t[i] & 0xfb) != 0x48 || t[i + 1] != 0x8d || (t[i + 2] & 0xc7) != 0x05) continue;
        int32_t d;
        memcpy(&d, t + i + 3, 4);
        if (text_va + i + 7 + (int64_t)d == target && n < max) out[n++] = text_va + i;
    }
    return n;
}

/* virtual addresses of every NUL-terminated occurrence of s in .rodata (strings may
 * be tail-merged, so s can also end a longer string) */
static size_t find_string(const char *s, uint64_t *out, size_t max) {
    const uint8_t *r = at(ro_va, ro_end - ro_va);
    size_t len = ro_end - ro_va, sl = strlen(s) + 1, n = 0;
    const uint8_t *p = r;
    while ((p = memmem(p, len - (size_t)(p - r), s, sl)) && n < max) {
        out[n++] = ro_va + (uint64_t)(p - r);
        p++;
    }
    return n;
}

static int code_has(uint64_t fn, size_t span, const char *bytes, size_t blen) {
    const uint8_t *c = at(fn, span);
    return c && memmem(c, span, bytes, blen) != NULL;
}

static float f32_at(uint64_t va) {
    const uint8_t *p = at(va, 4);
    float f = 0;
    if (p) memcpy(&f, p, 4);
    return f;
}

/* decode `[f3] [REX] 0f op modrm(rip) disp32` at c; returns length, target in *tgt */
static int rip_sse(const uint8_t *c, uint64_t va, int f3, uint8_t op, uint64_t *tgt) {
    int i = 0;
    if (f3) {
        if (c[i] != 0xf3) return 0;
        i++;
    }
    if ((c[i] & 0xf0) == 0x40) i++;
    if (c[i] != 0x0f || c[i + 1] != op || (c[i + 2] & 0xc7) != 0x05) return 0;
    int32_t d;
    memcpy(&d, c + i + 3, 4);
    *tgt = va + (uint64_t)(i + 7) + (int64_t)d;
    return i + 7;
}

/* ---- the targets --------------------------------------------------------- */

static uint64_t scaler_vt, typeface_vt;

static void find_scaler(void) {
    uint64_t file[8], badf[8], refs[16];
    size_t nf = find_string("../../third_party/skia/src/ports/SkTypeface_fontations.cpp", file, 8);
    size_t nb = find_string("Bad format", badf, 8);
    if (!nf || !nb) die("Skia anchor strings not found (not a Chrome with Fontations?)");
    uint64_t site = 0;
    int nsites = 0;
    for (size_t i = 0; i < nf; i++) {
        size_t nr = lea_refs(file[i], refs, 16);
        for (size_t k = 0; k < nr; k++) {
            /* the message is loaded right next to the file name */
            const uint8_t *c = at(refs[k] - 32, 64);
            for (int o = 0; c && o + 7 <= 64; o++) {
                if ((c[o] & 0xfb) != 0x48 || c[o + 1] != 0x8d || (c[o + 2] & 0xc7) != 0x05) continue;
                int32_t d;
                memcpy(&d, c + o + 3, 4);
                uint64_t t = refs[k] - 32 + (uint64_t)o + 7 + (int64_t)d;
                for (size_t b = 0; b < nb; b++)
                    if (t == badf[b]) {
                        if (site != refs[k]) nsites++;
                        site = refs[k];
                    }
            }
        }
    }
    if (nsites != 1) die("SK_ABORT(\"Bad format\") in SkTypeface_fontations.cpp: %d sites, expected 1", nsites);
    uint64_t fn = fn_start(site);
    if (!fn || site - fn > 0x1000) die("generateImage: no function start before %#lx", site);
    uint64_t where[8];
    size_t nw = slots_holding(fn, where, 8);
    for (size_t i = 0; i < nw; i++) {
        uint64_t vt = vtable_start(where[i]);
        if ((where[i] - vt) / 8 == 3 && vtable_len(vt) == 7) {
            if (scaler_vt) die("SkFontationsScalerContext: more than one vtable candidate");
            scaler_vt = vt;
        }
    }
    if (!scaler_vt) die("SkFontationsScalerContext vtable not found (generateImage %#lx)", fn);

    /* layout checks: generateImage dispatches on SkGlyph::fScalerContextBits (+0x2a),
     * generateMetrics sets GlyphMetrics::extraBits (+0x1a) = PATH and
     * computeFromPath (+0x1d) = true */
    if (!code_has(ptr_at(scaler_vt + 24), 0x40, "\x0f\xb7\x46\x2a", 4))
        die("generateImage does not read SkGlyph+0x2a: Skia layout changed");
    const uint8_t *m = at(ptr_at(scaler_vt + 16), 0x2000);
    int ok = 0;
    for (int i = 0; m && i + 10 < 0x2000 && !ok; i++)
        if (m[i] == 0x66 && m[i + 1] == 0xc7 && (m[i + 2] & 0xf8) == 0x40 && m[i + 3] == 0x1a &&
            m[i + 4] == 1 && m[i + 5] == 0 && m[i + 6] == 0xc6 && m[i + 8] == 0x1d && m[i + 9] == 1)
            ok = 1;
    if (!ok) die("generateMetrics does not set GlyphMetrics+0x1a/+0x1d: Skia layout changed");
}

static void find_typeface(void) {
    uint64_t refs[16], where[8];
    size_t nr = lea_refs(scaler_vt, refs, 16);
    for (size_t i = 0; i < nr; i++) {
        uint64_t fn = fn_start(refs[i]);
        size_t nw = slots_holding(fn, where, 8);
        for (size_t k = 0; k < nw; k++) {
            uint64_t vt = vtable_start(where[k]);
            uint64_t idx = (where[k] - vt) / 8;
            if ((idx == 7 || idx == 8) && vtable_len(vt) == 34) {
                if (typeface_vt && typeface_vt != vt) die("SkTypeface_Fontations: more than one vtable candidate");
                typeface_vt = vt;
            }
        }
    }
    if (!typeface_vt) die("SkTypeface_Fontations vtable not found");
    /* onOpenStream: *ttcIndex = fTtcIndex (+0x38); stream over fFontData (+0x30) */
    uint64_t os = ptr_at(typeface_vt + 13 * 8);
    if (!code_has(os, 0x30, "\x8b\x47\x38\x89\x06", 5))
        die("onOpenStream does not read fTtcIndex at +0x38: Skia layout changed");
    const uint8_t *c = at(os, 0x30);
    int ok = 0;
    for (int i = 0; c && i + 4 <= 0x30; i++)
        if ((c[i] & 0xf8) == 0x48 && c[i + 1] == 0x8b && (c[i + 2] & 0xc0) == 0x40 && c[i + 3] == 0x30) ok = 1;
    if (!ok) die("onOpenStream does not read fFontData at +0x30: Skia layout changed");
    /* onFilterRec: reads the 16-bit fFlags (+0x36 in the rec) and clears
     * kGenA8FromLCD (0x800) with an `and r32, imm32` */
    uint64_t fr = ptr_at(typeface_vt + 9 * 8);
    c = at(fr, 0x100);
    int rd = 0, clr = 0;
    for (int i = 0; c && i + 6 <= 0x100; i++) {
        if (c[i] == 0x0f && c[i + 1] == 0xb7 && (c[i + 2] & 0xc0) == 0x40 && c[i + 3] == 0x36) rd = 1;
        uint32_t imm;
        if (c[i] == 0x25) memcpy(&imm, c + i + 1, 4);
        else if (c[i] == 0x81 && (c[i + 1] & 0xf8) == 0xe0 && i + 6 <= 0x100) memcpy(&imm, c + i + 2, 4);
        else continue;
        if ((imm >> 16) == 0xffff && !(imm & 0x800)) clr = 1;
    }
    if (!rd || !clr) die("onFilterRec does not clear kGenA8FromLCD in fFlags at +0x36: Skia layout changed");
}

static int find_blink(uint64_t *where, uint8_t orig[6], uint8_t repl[6], int *len) {
    const uint8_t *t = at(text_va, text_end - text_va);
    size_t tl = text_end - text_va;
    int found = 0;
    for (const uint8_t *p = t; (p = memmem(p, tl - (size_t)(p - t), "\x58\x4d\x44\x56", 4)); p++) {
        uint64_t site = text_va + (uint64_t)(p - t);
        uint64_t lo = site > text_va + 0x800 ? site - 0x800 : text_va;
        uint64_t hi = site + 0x800 < text_end - 64 ? site + 0x800 : text_end - 64;
        for (uint64_t va = lo; va < hi; va++) {
            const uint8_t *c = at(va, 64);
            uint64_t one, t2, t3;
            int n = rip_sse(c, va, 0, 0x2e, &one); /* ucomiss xmm, [rip+one] */
            if (!n || f32_at(one) != 1.0f) continue;
            int jb = n, jl;
            if (c[jb] == 0x72) jl = 2;
            else if (c[jb] == 0x0f && c[jb + 1] == 0x82) jl = 6;
            else continue;
            int a = rip_sse(c + jb + jl, va + (uint64_t)(jb + jl), 1, 0x58, &t2); /* addss xmm,[rip] */
            if (!a || f32_at(t2) != 1.0f) continue;
            int minus = 0;
            for (int o = jb + jl + a; o < 48 && !minus; o++)
                if (rip_sse(c + o, va + (uint64_t)o, 1, 0x58, &t3) && f32_at(t3) == -1.0f) minus = 1;
            if (!minus) continue;
            if (found && *where == va + (uint64_t)jb) continue;
            found++;
            *where = va + (uint64_t)jb;
            *len = jl;
            memcpy(orig, c + jb, (size_t)jl);
            if (jl == 2) {
                repl[0] = 0xeb;
                repl[1] = c[jb + 1];
            } else {
                int32_t d;
                memcpy(&d, c + jb + 2, 4);
                d += 1;
                repl[0] = 0xe9;
                memcpy(repl + 1, &d, 4);
                repl[5] = 0x90;
            }
        }
    }
    return found;
}

static uint64_t find_gtk(uint64_t *fn_out) {
    uint64_t s[4], refs[8], where[8];
    size_t ns = find_string("set_transient_for_exported not supported in GTK version ", s, 4);
    uint64_t vt = 0;
    for (size_t i = 0; i < ns; i++) {
        size_t nr = lea_refs(s[i], refs, 8);
        for (size_t k = 0; k < nr; k++) {
            uint64_t fn = fn_start(refs[k]);
            size_t nw = slots_holding(fn, where, 8);
            for (size_t w = 0; w < nw; w++) {
                uint64_t v = vtable_start(where[w]);
                if ((where[w] - v) / 8 == 4 && vtable_len(v) == 10) {
                    if (vt && vt != v) return 0;
                    vt = v;
                }
            }
        }
    }
    if (!vt) return 0;
    /* slot 8 must be `return true`: [push rbp; mov rbp,rsp;] mov al,1 / mov eax,1 ... ret */
    uint64_t fn = ptr_at(vt + 64);
    const uint8_t *c = at(fn, 16);
    if (!c) return 0;
    int i = 0;
    if (c[0] == 0x55 && c[1] == 0x48 && c[2] == 0x89 && c[3] == 0xe5) i = 4;
    if (c[i] == 0xb0 && c[i + 1] == 1) i += 2;
    else if (c[i] == 0xb8 && c[i + 1] == 1 && !c[i + 2] && !c[i + 3] && !c[i + 4]) i += 5;
    else return 0;
    if (c[i] == 0x5d) i++;
    if (c[i] != 0xc3) return 0;
    *fn_out = fn;
    return vt;
}

/* is fn a bare `return false`? */
static int returns_false(uint64_t fn) {
    const uint8_t *c = at(fn, 16);
    if (!c) return 0;
    int i = 0;
    if (c[0] == 0x55 && c[1] == 0x48 && c[2] == 0x89 && c[3] == 0xe5) i = 4;
    if (c[i] == 0x31 && c[i + 1] == 0xc0) i += 2;       /* xor eax,eax */
    else if (c[i] == 0x30 && c[i + 1] == 0xc0) i += 2;  /* xor al,al */
    else if (c[i] == 0xb0 && c[i + 1] == 0) i += 2;     /* mov al,0 */
    else return 0;
    if (c[i] == 0x5d) i++;
    return c[i] == 0xc3;
}

/* Google's build devirtualizes IncludeFontScaleInDeviceScale() (whole-program
 * devirtualization: GtkUiPlatformStub is the only implementation returning false), so
 * each call became `cmp [platform_vptr], &GtkUiPlatformStub::vtable; je <false path>`.
 * The Stub vtable is the other 10-slot vtable sharing the Wayland one's slot 6
 * (Stub::ShowGtkWindow, inherited) whose slot 8 returns false. Every such compare
 * followed by je/jne is rewritten to always take the "false" path, which is what
 * chromium-dwrite-scale.patch does. Returns the number of sites (patches in out). */
typedef struct { uint64_t va; int len; uint8_t orig[6], repl[6]; } code_patch;

static int find_scale_sites(uint64_t wayland_vt, code_patch *out, int max) {
    uint64_t fn6 = ptr_at(wayland_vt + 48), where[16], stub = 0;
    size_t nw = slots_holding(fn6, where, 16);
    for (size_t i = 0; i < nw; i++) {
        uint64_t v = vtable_start(where[i]);
        if (v == wayland_vt || (where[i] - v) / 8 != 6 || vtable_len(v) != 10) continue;
        if (!returns_false(ptr_at(v + 64))) continue;
        if (stub && stub != v) return -1;
        stub = v;
    }
    if (!stub) return 0;
    uint64_t refs[16];
    size_t nr = lea_refs(stub, refs, 16);
    int n = 0;
    for (size_t k = 0; k < nr; k++) {
        const uint8_t *c = at(refs[k], 20);
        if (!c) continue;
        int reg = ((c[2] >> 3) & 7) | ((c[0] & 4) << 1); /* lea destination register */
        /* cmp [base], reg: REX.W(+R/B) 39 modrm(mod 00, reg) */
        int i = 7;
        if ((c[i] & 0xf8) != 0x48 || c[i + 1] != 0x39 || (c[i + 2] & 0xc0) != 0) continue;
        if ((((c[i + 2] >> 3) & 7) | ((c[i] & 4) << 1)) != reg || (c[i + 2] & 7) == 4 || (c[i + 2] & 7) == 5) continue;
        i += 3;
        code_patch p = {.va = refs[k] + (uint64_t)i};
        if (c[i] == 0x0f && (c[i + 1] == 0x84 || c[i + 1] == 0x85)) {
            p.len = 6;
            memcpy(p.orig, c + i, 6);
            if (c[i + 1] == 0x84) { /* je false-path -> jmp */
                int32_t d;
                memcpy(&d, c + i + 2, 4);
                d += 1;
                p.repl[0] = 0xe9;
                memcpy(p.repl + 1, &d, 4);
                p.repl[5] = 0x90;
            } else { /* jne true-path -> never */
                memcpy(p.repl, "\x66\x0f\x1f\x44\x00\x00", 6);
            }
        } else if (c[i] == 0x74 || c[i] == 0x75) {
            p.len = 2;
            memcpy(p.orig, c + i, 2);
            p.repl[0] = c[i] == 0x74 ? 0xeb : 0x66;
            p.repl[1] = c[i] == 0x74 ? c[i + 1] : 0x90;
        } else {
            continue;
        }
        if (n < max) out[n++] = p;
    }
    return n;
}

/* ---- Windows user agent: the platform Chrome reports besides the UA string ------
 * With --user-agent, Chrome still says Linux in the client hints (Sec-CH-UA-Platform,
 * navigator.userAgentData.platform) and in navigator.platform. Both are built from
 * immediates in Google's build; these patches make them "Windows" and "Win32", and are
 * applied by the hook only when the --user-agent value is a Windows one. */
typedef struct { uint64_t va; int len; uint8_t orig[32], repl[32]; } ua_patch;

/* start of the function holding addr: back to the int3 padding before `push rbp; mov rbp,rsp` */
static uint64_t fn_start_pad(uint64_t addr) {
    for (uint64_t va = addr; va + 0x4000 > addr && va > text_va; va--) {
        const uint8_t *c = at(va - 1, 5);
        if (c && c[0] == 0xcc && c[1] == 0x55 && c[2] == 0x48 && c[3] == 0x89 && c[4] == 0xe5) return va;
    }
    return 0;
}

/* embedder_support::GetUserAgentMetadata: platform = std::string("Linux"), inlined as
 *   lea  rX, [rbp+S-0x12] ... movb [rX+0x12], 5          (libc++ short size byte;
 *                                                         Chrome 159+: movb [rbp+S+0x17], 5)
 *   movl [rbp+S], 'Linu' ; movw [rbp+S+4], 'x\0' ; cmpb [r..+0x17], 0
 * shortly before it calls GetUserAgentFromCommandLine (which logs "Ignored invalid
 * value for flag --"). Becomes "Windows": size 7, and the two stores one 8-byte store
 * through rax (dead there: the next instructions reload it). */
static int find_ua_platform(ua_patch *out) {
    uint64_t s[4], refs[8], getua = 0;
    size_t ns = find_string("Ignored invalid value for flag --", s, 4);
    for (size_t i = 0; i < ns; i++) {
        size_t nr = lea_refs(s[i], refs, 8);
        for (size_t k = 0; k < nr; k++) {
            uint64_t f = fn_start_pad(refs[k]);
            if (!f || (getua && getua != f)) return -1;
            getua = f;
        }
    }
    if (!getua) return 0;
    const uint8_t *t = at(text_va, text_end - text_va);
    size_t tl = text_end - text_va;
    int found = 0;
    static const uint8_t linu[] = {0x4c, 0x69, 0x6e, 0x75};
    for (const uint8_t *p = t + 6; (p = memmem(p, tl - (size_t)(p - t) - 32, linu, 4)); p++) {
        const uint8_t *c = p - 6;
        uint64_t va = text_va + (uint64_t)(c - t);
        int32_t d1, d2;
        if (c[0] != 0xc7 || c[1] != 0x85) continue;                       /* movl [rbp+d1], imm32 */
        memcpy(&d1, c + 2, 4);
        if (c[10] != 0x66 || c[11] != 0xc7 || c[12] != 0x85 || c[17] != 'x' || c[18] != 0) continue;
        memcpy(&d2, c + 13, 4);
        if (d2 != d1 + 4) continue;
        int cmp = (c[19] == 0x41 && c[20] == 0x80) || c[19] == 0x80;       /* cmpb [r+0x17], 0 */
        int ci = c[19] == 0x41 ? 21 : 20;
        if (!cmp || (c[ci] & 0xf8) != 0x78 || c[ci + 1] != 0x17 || c[ci + 2] != 0) continue;
        /* the call to GetUserAgentFromCommandLine follows */
        const uint8_t *a = at(va, 0x100);
        int calls = 0;
        for (int o = 19; a && o + 5 <= 0x100 && !calls; o++) {
            int32_t d;
            memcpy(&d, a + o + 1, 4);
            if (a[o] == 0xe8 && va + (uint64_t)o + 5 + (int64_t)d == getua) calls = 1;
        }
        if (!calls) continue;
        /* the size byte: lea r, [rbp+d3] ... movb [r+d8], 5 with d3 + d8 == d1 + 23 */
        const uint8_t *b = at(va - 0x40, 0x40);
        uint64_t szva = 0;
        int nsz = 0;
        for (int o = 0; b && o + 4 <= 0x40; o++) {
            /* Chrome 159+: movb [rbp+d1+23], 5 directly */
            if (o + 7 <= 0x40 && b[o] == 0xc6 && b[o + 1] == 0x85 && b[o + 6] == 5) {
                int32_t d8;
                memcpy(&d8, b + o + 2, 4);
                if (d8 == d1 + 23) {
                    szva = va - 0x40 + (uint64_t)o + 6;
                    nsz++;
                    continue;
                }
            }
            if (b[o] != 0xc6 || (b[o + 1] & 0xf8) != 0x40 || b[o + 3] != 5) continue;
            int reg = b[o + 1] & 7;
            for (int l = 0; l + 7 <= o; l++) {
                int32_t d3;
                memcpy(&d3, b + l + 3, 4);
                if (b[l] == 0x48 && b[l + 1] == 0x8d && b[l + 2] == (0x85 | reg << 3) &&
                    d3 + (int8_t)b[o + 2] == d1 + 23) {
                    szva = va - 0x40 + (uint64_t)o + 3;
                    nsz++;
                    break;
                }
            }
        }
        if (nsz != 1) continue;
        if (found++) continue;
        out[0] = (ua_patch){.va = szva, .len = 1, .orig = {5}, .repl = {7}};
        ua_patch *q = &out[1];
        q->va = va;
        q->len = 19;
        memcpy(q->orig, c, 19);
        static const uint8_t mov[] = {0x48, 0xb8, 'W', 'i', 'n', 'd', 'o', 'w', 's', 0, 0x48, 0x89, 0x85};
        memcpy(q->repl, mov, sizeof mov); /* movabs rax, "Windows"; mov [rbp+d1], rax; xchg ax,ax */
        memcpy(q->repl + 13, &d1, 4);
        q->repl[17] = 0x66;
        q->repl[18] = 0x90;
    }
    return found;
}

/* navigator.platform: blink::NavigatorBase::platform() and Navigator::platform() (window),
 * GetReducedNavigatorPlatform inlined, each allocate a StringImpl "Linux x86_64" (24 bytes):
 *   movabs r, 0x0000000c00000001 (refcount 1, length 12) ; mov [rax], r ; movl [rax+8], 1
 * then the 12 characters either from immediates
 *   movabs r, "Linux x8" ; mov [rax+0xc], r ; movl [rax+0x14], "6_64"
 * or loaded from the .rodata literal
 *   mov r, [rip+lit] ; mov [rax+0xc], r ; mov r32, [rip+lit+8] ; mov [rax+0x14], r32
 * Becomes "Win32": length 5 and the first 8 characters "Win32\0\0\0" (the rest is never
 * read). The hash is not stored (computed on first use), so nothing else depends on the
 * text. Returns the number of sites (3 patches each in out). */
static int find_ua_navigator(ua_patch *out, int max) {
    const uint8_t *t = at(text_va, text_end - text_va);
    size_t tl = text_end - text_va;
    int found = 0;
    static const uint8_t tail[] = {0xc7, 0x40, 0x08, 0x01, 0x00, 0x00, 0x00}; /* movl [rax+8], 1 */
    static const uint8_t hdr[] = {1, 0, 0, 0, 0x0c, 0, 0, 0};
    for (const uint8_t *p = t + 0x40; (p = memmem(p, tl - (size_t)(p - t) - 32, tail, 7)); p++) {
        const uint8_t *h = p - 13; /* movabs r', 0xc00000001 ; mov [rax], r' */
        uint64_t hva = text_va + (uint64_t)(h - t);
        if (h[0] != 0x48 || (h[1] & 0xf8) != 0xb8 || memcmp(h + 2, hdr, 8)) continue;
        if (h[10] != 0x48 || h[11] != 0x89 || h[12] != ((h[1] & 7) << 3)) continue;
        /* allocated with size 0x18 (mov esi, 0x18 shortly before) */
        if (!code_has(hva - 0x30, 0x30, "\xbe\x18\x00\x00\x00", 5)) continue;
        const uint8_t *c = p + 7;
        uint64_t va = hva + 20;
        int r = c[1] & 7;
        ua_patch q = {.va = va, .len = 0};
        if (c[0] == 0x48 && (c[1] & 0xf8) == 0xb8 && !memcmp(c + 2, "Linux x8", 8) &&
            c[10] == 0x48 && c[11] == 0x89 && c[12] == (0x48 | r << 3) && c[13] == 0x0c &&
            c[14] == 0xc7 && c[15] == 0x40 && c[16] == 0x14 && !memcmp(c + 17, "6_64", 4)) {
            q.len = 21; /* imm64 store + imm32 store -> imm64 store + 7-byte nop */
        } else if (c[0] == 0x48 && c[1] == 0x8b && (c[2] & 0xc7) == 0x05) {
            r = (c[2] >> 3) & 7;
            int32_t d1, d2;
            memcpy(&d1, c + 3, 4);
            const uint8_t *lit = at(va + 7 + (uint64_t)(int64_t)d1, 13);
            if (!lit || memcmp(lit, "Linux x86_64", 13)) continue;
            if (c[7] != 0x48 || c[8] != 0x89 || c[9] != (0x40 | r << 3) || c[10] != 0x0c) continue;
            if (c[11] != 0x8b || c[12] != (0x05 | r << 3) || c[17] != 0x89 || c[18] != (0x40 | r << 3) || c[19] != 0x14)
                continue;
            memcpy(&d2, c + 13, 4);
            if (va + 7 + (uint64_t)(int64_t)d1 + 8 != va + 17 + (uint64_t)(int64_t)d2) continue;
            q.len = 20;
        } else {
            continue;
        }
        if (found + 1 > max) return -1;
        memcpy(q.orig, c, (size_t)q.len);
        /* movabs r, "Win32" ; mov [rax+0xc], r ; nop */
        q.repl[0] = 0x48;
        q.repl[1] = (uint8_t)(0xb8 | r);
        memcpy(q.repl + 2, "Win32\0\0\0", 8);
        q.repl[10] = 0x48, q.repl[11] = 0x89, q.repl[12] = (uint8_t)(0x48 | r << 3), q.repl[13] = 0x0c;
        static const uint8_t nop7[] = {0x0f, 0x1f, 0x80, 0, 0, 0, 0}, nop6[] = {0x66, 0x0f, 0x1f, 0x44, 0, 0};
        memcpy(q.repl + 14, q.len == 21 ? nop7 : nop6, (size_t)q.len - 14);
        out[2 * found] = (ua_patch){.va = hva + 6, .len = 1, .orig = {0x0c}, .repl = {5}};
        out[2 * found + 1] = q;
        found++;
    }
    return found;
}

static void hex(const uint8_t *b, int n) {
    for (int i = 0; i < n; i++) printf("%02x", b[i]);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s /opt/google/chrome/chrome\n", argv[0]);
        return 2;
    }
    int fd = open(argv[1], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) die("cannot open %s", argv[1]);
    img_size = (size_t)st.st_size;
    img = mmap(NULL, img_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (img == MAP_FAILED) die("mmap failed");
    eh = (const Elf64_Ehdr *)img;
    if (img_size < sizeof *eh || memcmp(eh->e_ident, ELFMAG, SELFMAG) || eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_machine != EM_X86_64)
        die("%s: not an x86-64 ELF", argv[1]);
    ph = (const Elf64_Phdr *)(img + eh->e_phoff);

    const Elf64_Shdr *sh = (const Elf64_Shdr *)(img + eh->e_shoff);
    const char *shstr = (const char *)img + sh[eh->e_shstrndx].sh_offset;
    const uint8_t *note = NULL;
    for (int i = 0; i < eh->e_shnum; i++) {
        const char *n = shstr + sh[i].sh_name;
        if (!strcmp(n, ".text")) text_va = sh[i].sh_addr, text_end = sh[i].sh_addr + sh[i].sh_size;
        if (!strcmp(n, ".rodata")) ro_va = sh[i].sh_addr, ro_end = sh[i].sh_addr + sh[i].sh_size;
        if (!strcmp(n, ".note.gnu.build-id")) note = img + sh[i].sh_offset;
    }
    if (!text_va || !ro_va) die("no .text/.rodata section");
    if (!note) die("no build id");
    const Elf64_Nhdr *nh = (const Elf64_Nhdr *)note;
    const uint8_t *bid = note + sizeof *nh + ((nh->n_namesz + 3) & ~3u);

    load_relocs();
    find_scaler();
    find_typeface();

    printf("# google-chrome-dwrite hook points for %s\n", argv[1]);
    printf("build_id ");
    hex(bid, (int)nh->n_descsz);
    printf("\n");
    printf("scaler_vtable %#lx\n", scaler_vt);
    printf("scaler_metrics %#lx\n", ptr_at(scaler_vt + 16));
    printf("scaler_image %#lx\n", ptr_at(scaler_vt + 24));
    printf("scaler_path %#lx\n", ptr_at(scaler_vt + 32));
    printf("scaler_fontmetrics %#lx\n", ptr_at(scaler_vt + 48));
    printf("typeface_vtable %#lx\n", typeface_vt);
    printf("typeface_filterrec %#lx\n", ptr_at(typeface_vt + 72));

    uint64_t bw = 0;
    uint8_t bo[6], br[6];
    int bl = 0;
    int nb = find_blink(&bw, bo, br, &bl);
    /* code <feature> <va> <original bytes> <replacement bytes> */
    if (nb == 1) {
        printf("code line-metrics %#lx ", bw);
        hex(bo, bl);
        printf(" ");
        hex(br, bl);
        printf("\n");
    } else {
        warn("Blink ascent/descent borrow: %d candidates, not patched (line boxes may be 1px off)", nb);
    }

    uint64_t gfn = 0, gvt = find_gtk(&gfn);
    code_patch cp[8];
    int ns = gvt ? find_scale_sites(gvt, cp, 8) : 0;
    if (gvt) printf("gtk_wayland_vtable %#lx\ngtk_font_scale %#lx\n", gvt, gfn);
    if (ns == 2) { /* GtkUi::GetDisplayConfig and GtkUi::InitializeFontSettings */
        for (int i = 0; i < ns; i++) {
            printf("code text-scale %#lx ", cp[i].va);
            hex(cp[i].orig, cp[i].len);
            printf(" ");
            hex(cp[i].repl, cp[i].len);
            printf("\n");
        }
    } else if (ns == 0 && gvt) {
        /* not devirtualized: the vtable hook alone does it */
    } else {
        warn("desktop text scale: %d devirtualized call sites (expected 2), not patched: "
             "the text size setting keeps changing page zoom", ns);
    }
    /* Windows user agent (applied only with a Windows --user-agent) */
    ua_patch up[2], un[8];
    /* one platform site; two navigator.platform sites (NavigatorBase, window Navigator) */
    int nup = find_ua_platform(up), nun = find_ua_navigator(un, 4);
    struct { const char *what; ua_patch *p; int n, found, want; } ua[] = {
        {"ua-platform", up, 2, nup, 1}, {"ua-navigator", un, 2 * (nun > 0 ? nun : 0), nun, 2}};
    for (int k = 0; k < 2; k++) {
        if (ua[k].found != ua[k].want) {
            warn("%s: %d candidates (expected %d), not patched (with --windows-user-agent, %s still says Linux)",
                 ua[k].what, ua[k].found, ua[k].want, k ? "navigator.platform" : "the client hints platform");
            continue;
        }
        for (int i = 0; i < ua[k].n; i++) {
            printf("code %s %#lx ", ua[k].what, ua[k].p[i].va);
            hex(ua[k].p[i].orig, ua[k].p[i].len);
            printf(" ");
            hex(ua[k].p[i].repl, ua[k].p[i].len);
            printf("\n");
        }
    }
    printf("features glyphs fake-bold font-metrics%s%s%s%s\n", nb == 1 ? " line-metrics" : "",
           (ns == 2 || (ns == 0 && gvt)) ? " text-scale" : "", nup == 1 ? " ua-platform" : "",
           nun == 2 ? " ua-navigator" : "");
    return 0;
}
