#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "loader/dl_elf.h"

#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "loader/weft_loader.h"

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef SHT_GNU_verneed
#define SHT_GNU_verneed 0x6ffffffe
#endif

#define ELF_MAX_LOADS 128u
#define ELF_MAX_DYNAMIC 8192u
#define ELF_MAX_SYMS (1u << 20)
#define ELF_MAX_GRAPH_DEPTH 512u
#define ELF_MAX_GRAPH_VISITED 4096u
#define ELF_MAX_NEEDED_DIAG 4096u

typedef struct elf_load_seg {
    uint64_t vaddr;
    uint64_t offset;
    uint64_t filesz;
    uint64_t memsz;
} elf_load_seg;

typedef struct elf_dyn_info {
    int valid;
    elf_load_seg loads[ELF_MAX_LOADS];
    size_t nloads;
    size_t dyn_off;
    size_t dyn_count;
    const unsigned char *strtab;
    size_t strsize;
    uint64_t strtab_va;
    uint64_t symtab_va;
    uint64_t syment;
    uint64_t hash_va;
    uint64_t gnu_hash_va;
    uint64_t rela_va;
    uint64_t relasz;
    uint64_t relaent;
    uint64_t jmprel_va;
    uint64_t pltrelsz;
    uint64_t pltrel;
    uint64_t verneed_va;
    uint64_t verneednum;
    int has_bind_now;
} elf_dyn_info;

typedef struct elf_image {
    const unsigned char *data;
    size_t size;
    int fd;
    int mapped;
} elf_image;

typedef struct elf_meta {
    int valid;
    int has_ifunc;
    int has_bind_now;
    char **needed;
    size_t needed_count;
    size_t needed_cap;
    char *rpath;
    char *runpath;
    char *soname;
    char versions[768];
} elf_meta;

static void meta_free(elf_meta *m)
{
    size_t i;

    if (!m)
        return;
    for (i = 0; i < m->needed_count; i++)
        free(m->needed[i]);
    free(m->needed);
    free(m->rpath);
    free(m->runpath);
    free(m->soname);
    memset(m, 0, sizeof(*m));
}

static char *dup_range(const char *s, size_t len)
{
    char *p = (char *)malloc(len + 1);

    if (!p)
        return NULL;
    memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static int image_open(const char *path, elf_image *img)
{
    struct stat st;
    void *map;

    memset(img, 0, sizeof(*img));
    img->fd = -1;
    if (!path || !path[0])
        return 0;
    img->fd = open(path, O_RDONLY | O_CLOEXEC);
    if (img->fd < 0)
        return 0;
    if (fstat(img->fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(img->fd);
        img->fd = -1;
        return 0;
    }
    if ((uint64_t)st.st_size > (uint64_t)512u * 1024u * 1024u) {
        close(img->fd);
        img->fd = -1;
        return 0;
    }
    map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, img->fd, 0);
    if (map == MAP_FAILED) {
        close(img->fd);
        img->fd = -1;
        return 0;
    }
    img->data = (const unsigned char *)map;
    img->size = (size_t)st.st_size;
    img->mapped = 1;
    return 1;
}

static void image_close(elf_image *img)
{
    if (!img)
        return;
    if (img->mapped && img->data)
        munmap((void *)img->data, img->size);
    if (img->fd >= 0)
        close(img->fd);
    memset(img, 0, sizeof(*img));
    img->fd = -1;
}

static int vaddr_to_off(const elf_image *img, const elf_dyn_info *di,
                        uint64_t va, uint64_t need, size_t *out_off,
                        size_t *out_avail)
{
    size_t i;

    for (i = 0; i < di->nloads; i++) {
        const elf_load_seg *seg = &di->loads[i];
        uint64_t delta;
        uint64_t off;
        uint64_t avail;
        if (va < seg->vaddr)
            continue;
        delta = va - seg->vaddr;
        if (delta >= seg->filesz)
            continue;
        avail = seg->filesz - delta;
        if (need > avail)
            continue;
        off = seg->offset + delta;
        if (off > img->size || need > img->size - (size_t)off)
            continue;
        if (out_off)
            *out_off = (size_t)off;
        if (out_avail)
            *out_avail = (size_t)(avail > img->size - (size_t)off
                                      ? img->size - (size_t)off
                                      : avail);
        return 1;
    }
    return 0;
}

static int offset_in_load(const elf_dyn_info *di, uint64_t vaddr,
                          uint64_t size)
{
    size_t i;
    for (i = 0; i < di->nloads; i++) {
        const elf_load_seg *seg = &di->loads[i];
        if (vaddr < seg->vaddr)
            continue;
        uint64_t delta = vaddr - seg->vaddr;
        if (delta > seg->memsz || size > seg->memsz - delta)
            continue;
        return 1;
    }
    return 0;
}

/* Returns 1 on valid x86_64 guest ELF, 0 for a non-guest/non-matching ELF,
 * and -1 for a malformed/over-limit x86_64 ELF. */
static int elf_dyn_setup(const elf_image *img, elf_dyn_info *di)
{
    const Elf64_Ehdr *eh;
    const unsigned char *phbase;
    uint64_t dynamic_off = 0;
    uint64_t dynamic_filesz = 0;
    size_t i;

    memset(di, 0, sizeof(*di));
    if (img->size < sizeof(Elf64_Ehdr))
        return 0;
    eh = (const Elf64_Ehdr *)img->data;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_ident[EI_DATA] != ELFDATA2LSB)
        return 0;
    if (eh->e_machine != EM_X86_64 || eh->e_type != ET_DYN)
        return 0;
    if (eh->e_phoff == 0 || eh->e_phnum == 0 || eh->e_phnum > 128 ||
        eh->e_phentsize < sizeof(Elf64_Phdr) || eh->e_phoff > img->size)
        return -1;
    if ((uint64_t)eh->e_phnum * eh->e_phentsize >
        img->size - (size_t)eh->e_phoff)
        return -1;
    phbase = img->data + eh->e_phoff;
    for (i = 0; i < eh->e_phnum; i++) {
        Elf64_Phdr ph;
        memcpy(&ph, phbase + i * eh->e_phentsize, sizeof(ph));
        if (ph.p_type == PT_LOAD) {
            if (di->nloads >= ELF_MAX_LOADS)
                return -1;
            if (ph.p_filesz > ph.p_memsz)
                return -1;
            if (ph.p_offset > img->size ||
                ph.p_filesz > img->size - (size_t)ph.p_offset)
                return -1;
            di->loads[di->nloads].vaddr = ph.p_vaddr;
            di->loads[di->nloads].offset = ph.p_offset;
            di->loads[di->nloads].filesz = ph.p_filesz;
            di->loads[di->nloads].memsz = ph.p_memsz;
            di->nloads++;
        } else if (ph.p_type == PT_DYNAMIC) {
            dynamic_off = ph.p_offset;
            dynamic_filesz = ph.p_filesz;
        }
    }
    if (di->nloads == 0 || dynamic_filesz == 0)
        return -1;
    if (dynamic_off > img->size ||
        dynamic_filesz > img->size - (size_t)dynamic_off ||
        dynamic_filesz % sizeof(Elf64_Dyn) != 0)
        return -1;
    di->dyn_off = (size_t)dynamic_off;
    di->dyn_count = (size_t)(dynamic_filesz / sizeof(Elf64_Dyn));
    if (di->dyn_count == 0 || di->dyn_count > ELF_MAX_DYNAMIC)
        return -1;

    for (i = 0; i < di->dyn_count; i++) {
        Elf64_Dyn dyn;
        memcpy(&dyn, img->data + di->dyn_off + i * sizeof(dyn), sizeof(dyn));
        if (dyn.d_tag == DT_NULL)
            break;
        switch (dyn.d_tag) {
        case DT_STRTAB: di->strtab_va = dyn.d_un.d_ptr; break;
        case DT_STRSZ: di->strsize = (size_t)dyn.d_un.d_val; break;
        case DT_SYMTAB: di->symtab_va = dyn.d_un.d_ptr; break;
        case DT_SYMENT: di->syment = dyn.d_un.d_val; break;
        case DT_HASH: di->hash_va = dyn.d_un.d_ptr; break;
        case DT_GNU_HASH: di->gnu_hash_va = dyn.d_un.d_ptr; break;
        case DT_RELA: di->rela_va = dyn.d_un.d_ptr; break;
        case DT_RELASZ: di->relasz = dyn.d_un.d_val; break;
        case DT_RELAENT: di->relaent = dyn.d_un.d_val; break;
        case DT_JMPREL: di->jmprel_va = dyn.d_un.d_ptr; break;
        case DT_PLTRELSZ: di->pltrelsz = dyn.d_un.d_val; break;
        case DT_PLTREL: di->pltrel = dyn.d_un.d_val; break;
        case DT_VERNEED: di->verneed_va = dyn.d_un.d_ptr; break;
        case DT_VERNEEDNUM: di->verneednum = dyn.d_un.d_val; break;
        case DT_BIND_NOW: di->has_bind_now = 1; break;
        case DT_FLAGS:
            if (dyn.d_un.d_val & DF_BIND_NOW)
                di->has_bind_now = 1;
            break;
        case DT_FLAGS_1:
            if (dyn.d_un.d_val & DF_1_NOW)
                di->has_bind_now = 1;
            break;
        default:
            break;
        }
    }
    if (!di->strtab_va || di->strsize == 0)
        return -1;
    {
        size_t off = 0;
        if (!vaddr_to_off(img, di, di->strtab_va, di->strsize, &off, NULL))
            return -1;
        di->strtab = img->data + off;
    }
    if (di->syment == 0)
        di->syment = sizeof(Elf64_Sym);
    if (di->syment < sizeof(Elf64_Sym))
        return -1;
    if (di->relaent == 0)
        di->relaent = sizeof(Elf64_Rela);
    if (di->relaent < sizeof(Elf64_Rela))
        return -1;
    di->valid = 1;
    return 1;
}

static char *strtab_at(const elf_dyn_info *di, size_t off)
{
    size_t max_len;
    const char *s;
    size_t len;

    if (!di->strtab || off >= di->strsize)
        return NULL;
    max_len = di->strsize - off;
    s = (const char *)(di->strtab + off);
    len = strnlen(s, max_len);
    if (len == max_len)
        return NULL;
    return dup_range(s, len);
}

static int elf_dynsym_info(const elf_image *img, const elf_dyn_info *di,
                           size_t *out_sym_off, size_t *out_count)
{
    size_t sym_off = 0;
    size_t count = 0;

    if (!di->symtab_va || !vaddr_to_off(img, di, di->symtab_va, 1, &sym_off,
                                        NULL))
        return -1;
    if (di->hash_va) {
        size_t off = 0;
        uint32_t hdr[2];
        if (!vaddr_to_off(img, di, di->hash_va, sizeof(hdr), &off, NULL))
            return -1;
        memcpy(hdr, img->data + off, sizeof(hdr));
        count = hdr[1];
        if (count == 0 || count > ELF_MAX_SYMS)
            return -1;
    } else if (di->gnu_hash_va) {
        size_t off = 0;
        uint32_t hdr[4];
        uint64_t buckets_off;
        uint64_t chains_off;
        uint64_t buckets_bytes;
        uint64_t chain_end;
        uint32_t max_bucket = 0;
        uint32_t max_idx = 0;
        uint32_t idx = 0;
        int have_chain = 0;
        size_t avail = 0;

        if (!vaddr_to_off(img, di, di->gnu_hash_va, sizeof(hdr), &off,
                          &avail))
            return -1;
        (void)avail;
        memcpy(hdr, img->data + off, sizeof(hdr));
        if (hdr[0] == 0 || hdr[0] > (1u << 20) || hdr[2] > (1u << 20))
            return -1;
        buckets_bytes = (uint64_t)hdr[0] * sizeof(uint32_t);
        buckets_off = (uint64_t)off + sizeof(hdr) +
                      (uint64_t)hdr[2] * sizeof(uint64_t);
        if (buckets_off > img->size ||
            buckets_bytes > img->size - (size_t)buckets_off)
            return -1;
        chains_off = buckets_off + buckets_bytes;
        for (uint32_t b = 0; b < hdr[0]; b++) {
            uint32_t val;
            memcpy(&val, img->data + buckets_off + (size_t)b * 4, 4);
            if (val > max_bucket)
                max_bucket = val;
        }
        if (max_bucket == 0) {
            count = hdr[1] > 0 ? hdr[1] : 1;
            if (count > ELF_MAX_SYMS)
                return -1;
        } else {
            if (max_bucket < hdr[1])
                return -1;
            for (uint32_t b = 0; b < hdr[0]; b++) {
                uint32_t val;
                memcpy(&val, img->data + buckets_off + (size_t)b * 4, 4);
                if (val == 0)
                    continue;
                if (val < hdr[1] || val >= ELF_MAX_SYMS)
                    return -1;
                idx = val - hdr[1];
                for (;;) {
                    uint64_t coff = chains_off + (uint64_t)idx * 4;
                    uint32_t chain;
                    if (idx >= ELF_MAX_SYMS || coff + 4 > img->size)
                        return -1;
                    memcpy(&chain, img->data + coff, 4);
                    if (chain & 1u)
                        break;
                    idx++;
                }
                if (!have_chain || idx > max_idx)
                    max_idx = idx;
                have_chain = 1;
            }
            chain_end = have_chain
                            ? (uint64_t)hdr[1] + max_idx + 1
                            : (uint64_t)(hdr[1] ? hdr[1] : 1);
            if (chain_end == 0 || chain_end > ELF_MAX_SYMS)
                return -1;
            count = (size_t)chain_end;
        }
    } else {
        if (img->size <= sym_off)
            return -1;
        count = (img->size - sym_off) / (size_t)di->syment;
        if (count == 0 || count > ELF_MAX_SYMS)
            return -1;
    }
    if ((uint64_t)count > (UINT64_MAX / di->syment))
        return -1;
    if ((uint64_t)count * di->syment > img->size - sym_off)
        return -1;
    if (out_sym_off)
        *out_sym_off = sym_off;
    if (out_count)
        *out_count = count;
    return 1;
}

/* Returns 1 on success/duplicate, -1 on over-long name or full buffer. */
static int add_version_name(elf_meta *m, const char *name)
{
    char needle[256];
    size_t cur;
    size_t nlen;
    int found = 0;
    const char *p;

    if (!name || !name[0])
        return 1;
    nlen = strlen(name);
    if (nlen >= sizeof(needle))
        return -1;
    memcpy(needle, name, nlen);
    needle[nlen] = '\0';

    cur = strlen(m->versions);
    p = m->versions;
    while ((p = strstr(p, needle)) != NULL) {
        int left_ok = (p == m->versions || p[-1] == ',' || p[-1] == ' ');
        int right_ok = (p[nlen] == '\0' || p[nlen] == ',');
        if (left_ok && right_ok) {
            found = 1;
            break;
        }
        p += nlen;
    }
    if (found)
        return 1;
    if (cur + (cur ? 2 : 0) + nlen + 1 >= sizeof(m->versions))
        return -1;
    if (cur) {
        memcpy(m->versions + cur, ", ", 2);
        cur += 2;
    }
    memcpy(m->versions + cur, needle, nlen);
    m->versions[cur + nlen] = '\0';
    return 1;
}

static int meta_add_needed(elf_meta *m, char *name)
{
    if (!name)
        return 1;
    if (m->needed_count >= ELF_MAX_NEEDED_DIAG) {
        free(name);
        return 0;
    }
    if (m->needed_count == m->needed_cap) {
        size_t ncap = m->needed_cap ? m->needed_cap * 2u : 8u;
        char **n = (char **)realloc(m->needed, ncap * sizeof(*n));
        if (!n) {
            free(name);
            return 0;
        }
        m->needed = n;
        m->needed_cap = ncap;
    }
    m->needed[m->needed_count++] = name;
    return 1;
}

static int parse_elf_meta(const char *path, elf_meta *m)
{
    elf_image img;
    elf_dyn_info di;
    size_t i;
    int ok = 0;
    int setup;

    memset(m, 0, sizeof(*m));
    if (!image_open(path, &img))
        return -1;
    setup = elf_dyn_setup(&img, &di);
    if (setup <= 0) {
        image_close(&img);
        return setup;
    }
    m->has_bind_now = di.has_bind_now;

    for (i = 0; i < di.dyn_count; i++) {
        Elf64_Dyn dyn;
        memcpy(&dyn, img.data + di.dyn_off + i * sizeof(dyn), sizeof(dyn));
        if (dyn.d_tag == DT_NULL)
            break;
        if (dyn.d_tag == DT_NEEDED) {
            char *s = strtab_at(&di, (size_t)dyn.d_un.d_val);
            if (!meta_add_needed(m, s))
                goto done;
        } else if (dyn.d_tag == DT_RPATH && !m->rpath) {
            m->rpath = strtab_at(&di, (size_t)dyn.d_un.d_val);
        } else if (dyn.d_tag == DT_RUNPATH && !m->runpath) {
            m->runpath = strtab_at(&di, (size_t)dyn.d_un.d_val);
        } else if (dyn.d_tag == DT_SONAME && !m->soname) {
            m->soname = strtab_at(&di, (size_t)dyn.d_un.d_val);
        }
    }

    {
        size_t sym_off = 0;
        size_t sym_count = 0;
        if (elf_dynsym_info(&img, &di, &sym_off, &sym_count) != 1)
            goto done;
        for (i = 0; i < sym_count; i++) {
            Elf64_Sym sym;
            memcpy(&sym, img.data + sym_off + i * (size_t)di.syment,
                   sizeof(sym));
            if (ELF64_ST_TYPE(sym.st_info) == STT_GNU_IFUNC &&
                sym.st_shndx != SHN_UNDEF) {
                if (!offset_in_load(&di, sym.st_value, 1))
                    goto done;
                m->has_ifunc = 1;
            }
        }
    }

    if (di.verneed_va && di.verneednum) {
        size_t off = 0;
        size_t avail = 0;
        uint64_t vn_count = 0;
        if (di.verneednum > 4096)
            goto done;
        if (!vaddr_to_off(&img, &di, di.verneed_va,
                          sizeof(Elf64_Verneed), &off, &avail))
            goto done;
        while (vn_count < di.verneednum) {
            Elf64_Verneed vn;
            uint64_t aux_off;
            unsigned j;
            if (off + sizeof(Elf64_Verneed) > img.size)
                goto done;
            memcpy(&vn, img.data + off, sizeof(vn));
            if (vn.vn_cnt > 4096)
                goto done;
            aux_off = (uint64_t)off + vn.vn_aux;
            if (aux_off < off || aux_off > img.size)
                goto done;
            for (j = 0; j < vn.vn_cnt; j++) {
                Elf64_Vernaux aux;
                char *name;
                int vrc;
                if (aux_off > img.size ||
                    sizeof(aux) > img.size - (size_t)aux_off)
                    goto done;
                memcpy(&aux, img.data + aux_off, sizeof(aux));
                name = strtab_at(&di, (size_t)aux.vna_name);
                if (name) {
                    vrc = add_version_name(m, name);
                    free(name);
                    if (vrc < 0)
                        goto done;
                }
                if (!aux.vna_next)
                    break;
                if (aux_off + aux.vna_next < aux_off ||
                    aux_off + aux.vna_next > img.size ||
                    sizeof(aux) > img.size - (size_t)(aux_off + aux.vna_next))
                    goto done;
                aux_off += aux.vna_next;
            }
            vn_count++;
            if (vn_count == di.verneednum)
                break;
            if (!vn.vn_next || off + vn.vn_next < off ||
                off + vn.vn_next > img.size ||
                sizeof(Elf64_Verneed) >
                    img.size - (size_t)(off + vn.vn_next))
                goto done;
            off += vn.vn_next;
        }
        (void)avail;
    }

    m->valid = 1;
    ok = 1;

done:
    image_close(&img);
    if (!ok)
        meta_free(m);
    return ok ? 1 : -1;
}

int weft_loader_elf_validate_range(const char *path, uint64_t vaddr,
                                   uint64_t size)
{
    elf_image img;
    elf_dyn_info di;
    int setup;
    int ok;

    if (!path || !path[0] || !image_open(path, &img))
        return 0;
    setup = elf_dyn_setup(&img, &di);
    if (setup != 1) {
        image_close(&img);
        return 0;
    }
    if (size == 0)
        size = 1;
    if (vaddr + size < vaddr)
        ok = 0;
    else
        ok = offset_in_load(&di, vaddr, size);
    image_close(&img);
    return ok;
}

int weft_loader_elf_visit_ifuncs(const char *path, weft_elf_ifunc_fn fn,
                                 void *user)
{
    elf_image img;
    elf_dyn_info di;
    size_t sym_off = 0;
    size_t count = 0;
    size_t i;
    int setup;
    int ret = -1;

    if (!fn || !path || !path[0])
        return -1;
    if (!image_open(path, &img))
        return -1;
    setup = elf_dyn_setup(&img, &di);
    if (setup <= 0) {
        image_close(&img);
        return setup;
    }
    if (elf_dynsym_info(&img, &di, &sym_off, &count) <= 0)
        goto done;
    for (i = 0; i < count; i++) {
        Elf64_Sym sym;
        char *name;
        memcpy(&sym, img.data + sym_off + i * (size_t)di.syment,
               sizeof(sym));
        if (ELF64_ST_TYPE(sym.st_info) != STT_GNU_IFUNC ||
            sym.st_shndx == SHN_UNDEF)
            continue;
        if (!offset_in_load(&di, sym.st_value, 1))
            goto done;
        name = strtab_at(&di, (size_t)sym.st_name);
        if (!name)
            continue;
        fn(name, sym.st_value, user);
        free(name);
    }
    ret = 1;

done:
    image_close(&img);
    return ret;
}

static int visit_rela_table(const elf_image *img, const elf_dyn_info *di,
                            uint64_t va, uint64_t size, uint64_t entsize,
                            size_t sym_off, size_t sym_count,
                            weft_elf_slot_fn fn, void *user)
{
    size_t table_off = 0;
    size_t table_size = 0;
    size_t i;

    if (!va || !size)
        return 1;
    if (entsize < sizeof(Elf64_Rela) || size % entsize != 0)
        return -1;
    if (size > UINT64_MAX - va)
        return -1;
    if (!vaddr_to_off(img, di, va, size, &table_off, &table_size))
        return -1;
    if (table_size < size)
        return -1;
    for (i = 0; i < size / entsize; i++) {
        Elf64_Rela rel;
        int type;
        size_t symidx;
        Elf64_Sym sym;
        char *name;

        memcpy(&rel, img->data + table_off + i * (size_t)entsize,
               sizeof(rel));
        type = (int)ELF64_R_TYPE(rel.r_info);
        symidx = (size_t)ELF64_R_SYM(rel.r_info);
        if (rel.r_offset + 8 < rel.r_offset ||
            !offset_in_load(di, rel.r_offset, 8))
            return -1;
        if (type == R_X86_64_IRELATIVE) {
            if (rel.r_addend < 0 ||
                !offset_in_load(di, (uint64_t)rel.r_addend, 1))
                return -1;
            fn("", rel.r_offset, (int64_t)rel.r_addend, type, user);
            continue;
        }
        if (type != R_X86_64_JUMP_SLOT && type != R_X86_64_GLOB_DAT &&
            type != R_X86_64_64)
            continue;
        if (symidx >= sym_count)
            return -1;
        memcpy(&sym, img->data + sym_off + symidx * (size_t)di->syment,
               sizeof(sym));
        name = strtab_at(di, (size_t)sym.st_name);
        if (!name)
            continue;
        fn(name, rel.r_offset, (int64_t)rel.r_addend, type, user);
        free(name);
    }
    return 1;
}

int weft_loader_elf_visit_reloc_slots(const char *path, weft_elf_slot_fn fn,
                                      void *user)
{
    elf_image img;
    elf_dyn_info di;
    size_t sym_off = 0;
    size_t sym_count = 0;
    int ret = -1;
    int has_jmprel = 0;
    int setup;

    if (!fn || !path || !path[0])
        return -1;
    if (!image_open(path, &img))
        return -1;
    setup = elf_dyn_setup(&img, &di);
    if (setup <= 0) {
        image_close(&img);
        return setup;
    }
    if (elf_dynsym_info(&img, &di, &sym_off, &sym_count) <= 0)
        goto done;
    if (di.rela_va && di.relasz) {
        if (visit_rela_table(&img, &di, di.rela_va, di.relasz, di.relaent,
                             sym_off, sym_count, fn, user) <= 0)
            goto done;
    }
    if (di.jmprel_va && di.pltrelsz && di.pltrel == DT_RELA) {
        uint64_t pstart = di.jmprel_va;
        uint64_t pend = di.jmprel_va + di.pltrelsz;
        if (di.rela_va && pstart >= di.rela_va &&
            pend <= di.rela_va + di.relasz)
            has_jmprel = 1;
        if (!has_jmprel &&
            visit_rela_table(&img, &di, di.jmprel_va, di.pltrelsz,
                             sizeof(Elf64_Rela), sym_off, sym_count, fn,
                             user) <= 0)
            goto done;
    }
    ret = 1;

done:
    image_close(&img);
    return ret;
}

static void origin_dir(const char *path, char *out, size_t outlen)
{
    const char *slash;

    if (!out || outlen == 0)
        return;
    out[0] = '\0';
    if (!path)
        return;
    slash = strrchr(path, '/');
    if (!slash) {
        if (outlen > 1) {
            out[0] = '.';
            out[1] = '\0';
        }
        return;
    }
    if (slash == path) {
        snprintf(out, outlen, "/");
        return;
    }
    {
        size_t len = (size_t)(slash - path);
        if (len >= outlen)
            len = outlen - 1;
        memcpy(out, path, len);
        out[len] = '\0';
    }
}

static int expand_origin(const char *in, const char *origin, char *out,
                         size_t outlen)
{
    size_t used = 0;
    const char *p = in;

    if (!in || !out || outlen == 0)
        return 0;
    while (*p) {
        const char *rep = NULL;
        size_t skip = 0;
        const char *dollar = strchr(p, '$');
        const char *segment_end;
        if (!dollar) {
            segment_end = p + strlen(p);
        } else if (strncmp(dollar, "$ORIGIN", 7) == 0) {
            segment_end = dollar;
            rep = origin;
            skip = 7;
        } else if (strncmp(dollar, "${ORIGIN}", 9) == 0) {
            segment_end = dollar;
            rep = origin;
            skip = 9;
        } else {
            const char *q = dollar + 1;
            const char *next = NULL;
            while ((q = strchr(q, '$')) != NULL) {
                if (strncmp(q, "$ORIGIN", 7) == 0 ||
                    strncmp(q, "${ORIGIN}", 9) == 0) {
                    next = q;
                    break;
                }
                q++;
            }
            if (next) {
                size_t len = (size_t)(next - p);
                if (used + len >= outlen)
                    return 0;
                memcpy(out + used, p, len);
                used += len;
                p = next;
                continue;
            }
            segment_end = NULL;
        }
        if (segment_end) {
            size_t len = (size_t)(segment_end - p);
            if (used + len >= outlen)
                return 0;
            memcpy(out + used, p, len);
            used += len;
            p = segment_end;
            if (rep) {
                size_t rlen = strlen(rep);
                if (used + rlen >= outlen)
                    return 0;
                memcpy(out + used, rep, rlen);
                used += rlen;
                p += skip;
            } else {
                if (used + 1 >= outlen)
                    return 0;
                out[used++] = *p++;
            }
        } else {
            size_t len = strlen(p);
            if (used + len >= outlen)
                return 0;
            memcpy(out + used, p, len);
            used += len;
            break;
        }
    }
    out[used] = '\0';
    return 1;
}

static int search_path_list(const char *list, const char *needed,
                            const char *origin, char *out, size_t outlen)
{
    const char *p = list;

    if (!list)
        return 0;
    while (*p) {
        const char *end = strchr(p, ':');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char entry[PATH_MAX];
        char expanded[PATH_MAX];

        if (len >= sizeof(entry))
            len = sizeof(entry) - 1;
        memcpy(entry, p, len);
        entry[len] = '\0';
        if (len > 0) {
            if (!expand_origin(entry, origin, expanded, sizeof(expanded)))
                expanded[0] = '\0';
            if (expanded[0]) {
                int n = snprintf(out, outlen, "%s/%s", expanded, needed);
                if (n > 0 && (size_t)n < outlen && access(out, R_OK) == 0)
                    return 1;
            }
        }
        if (!end)
            break;
        p = end + 1;
    }
    return 0;
}

int weft_loader_elf_has_bind_now(const char *path)
{
    elf_meta m;
    int result;
    int rc;

    if (!path || !path[0])
        return -1;
    rc = parse_elf_meta(path, &m);
    if (rc < 0)
        return rc;
    if (rc == 0)
        return 0;
    result = m.has_bind_now;
    meta_free(&m);
    return result ? 1 : 0;
}

typedef struct graph_ctx {
    char **visited;
    size_t count;
    size_t cap;
} graph_ctx;

/* Returns 1 found, 0 not found/non-guest, negative on parse/limit error. */
static int graph_scan(const char *path, const char *library_paths,
                      graph_ctx *ctx, unsigned depth)
{
    elf_meta m;
    char canon[PATH_MAX];
    char origin[PATH_MAX];
    size_t i;
    int result = 0;
    int parse_rc;
    const char *paths;

    if (!path || !path[0])
        return 0;
    if (depth > ELF_MAX_GRAPH_DEPTH)
        return -1;
    if (ctx->count >= ELF_MAX_GRAPH_VISITED)
        return -1;
    if (!realpath(path, canon))
        snprintf(canon, sizeof(canon), "%s", path);
    for (i = 0; i < ctx->count; i++) {
        if (strcmp(ctx->visited[i], canon) == 0)
            return 0;
    }
    if (ctx->count == ctx->cap) {
        size_t ncap = ctx->cap ? ctx->cap * 2u : 16u;
        char **nv = (char **)realloc(ctx->visited, ncap * sizeof(*nv));
        if (!nv)
            return -1;
        ctx->visited = nv;
        ctx->cap = ncap;
    }
    ctx->visited[ctx->count] = strdup(canon);
    if (!ctx->visited[ctx->count])
        return -1;
    ctx->count++;

    parse_rc = parse_elf_meta(canon, &m);
    if (parse_rc <= 0)
        return parse_rc; /* 0 non-guest, negative parse error */
    if (m.has_ifunc) {
        meta_free(&m);
        return 1;
    }
    origin_dir(canon, origin, sizeof(origin));
    paths = (library_paths && library_paths[0])
                ? library_paths
                : weft_loader_default_search_paths();

    for (i = 0; i < m.needed_count && !result; i++) {
        const char *needed = m.needed[i];
        char cand[PATH_MAX];

        if (strchr(needed, '/')) {
            char expanded[PATH_MAX];
            if (!expand_origin(needed, origin, expanded, sizeof(expanded)))
                continue;
            if (access(expanded, R_OK) != 0)
                continue;
            result = graph_scan(expanded, library_paths, ctx, depth + 1);
            continue;
        }
        if (search_path_list(m.rpath, needed, origin, cand, sizeof(cand))) {
            result = graph_scan(cand, library_paths, ctx, depth + 1);
            continue;
        }
        if (search_path_list(m.runpath, needed, origin, cand, sizeof(cand))) {
            result = graph_scan(cand, library_paths, ctx, depth + 1);
            continue;
        }
        if (search_path_list(paths, needed, origin, cand, sizeof(cand))) {
            result = graph_scan(cand, library_paths, ctx, depth + 1);
            continue;
        }
        if (origin[0]) {
            int n = snprintf(cand, sizeof(cand), "%s/%s", origin, needed);
            if (n > 0 && (size_t)n < sizeof(cand) &&
                access(cand, R_OK) == 0)
                result = graph_scan(cand, library_paths, ctx, depth + 1);
        }
    }
    meta_free(&m);
    return result;
}

int weft_loader_elf_graph_has_ifunc(const char *path,
                                    const char *library_paths)
{
    graph_ctx ctx;
    int result;
    size_t i;

    memset(&ctx, 0, sizeof(ctx));
    result = graph_scan(path, library_paths, &ctx, 0);
    for (i = 0; i < ctx.count; i++)
        free(ctx.visited[i]);
    free(ctx.visited);
    return result;
}

void weft_loader_ifunc_patch_values(int is_irelative, uint64_t resolver,
                                    uint64_t impl, int64_t addend,
                                    uint64_t *out_old, uint64_t *out_new)
{
    if (is_irelative) {
        if (out_old)
            *out_old = resolver;
        if (out_new)
            *out_new = impl;
    } else {
        if (out_old)
            *out_old = resolver + (uint64_t)addend;
        if (out_new)
            *out_new = impl + (uint64_t)addend;
    }
}

int weft_loader_elf_soname(const char *path, char *out, size_t outlen)
{
    elf_meta m;
    int result = 0;
    int rc;

    if (!out || outlen == 0)
        return -1;
    out[0] = '\0';
    if (!path || !path[0])
        return -1;
    rc = parse_elf_meta(path, &m);
    if (rc <= 0)
        return rc;
    if (m.soname && m.soname[0]) {
        snprintf(out, outlen, "%s", m.soname);
        result = out[0] != '\0';
    }
    meta_free(&m);
    return result;
}

int weft_loader_elf_required_versions(const char *path, char *out,
                                      size_t outlen)
{
    elf_meta m;
    int result = 0;
    int rc;

    if (!out || outlen == 0)
        return 0;
    out[0] = '\0';
    if (!path || !path[0])
        return -1;
    rc = parse_elf_meta(path, &m);
    if (rc <= 0)
        return rc;
    if (m.versions[0]) {
        snprintf(out, outlen, "%s", m.versions);
        result = out[0] != '\0';
    }
    meta_free(&m);
    return result;
}
