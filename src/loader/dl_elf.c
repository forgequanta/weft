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

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef SHT_GNU_verneed
#define SHT_GNU_verneed 0x6ffffffe
#endif

#define ELF_MAX_NEEDED 64
#define ELF_MAX_VISITED 64
#define ELF_MAX_DEPTH 16

typedef struct elf_meta {
    int valid;
    int has_ifunc;
    int has_bind_now;
    char *needed[ELF_MAX_NEEDED];
    size_t needed_count;
    char *rpath;
    char *runpath;
    char versions[768];
} elf_meta;

typedef struct elf_image {
    const unsigned char *data;
    size_t size;
    int fd;
    int mapped;
} elf_image;

static void meta_free(elf_meta *m)
{
    size_t i;

    if (!m)
        return;
    for (i = 0; i < m->needed_count; i++)
        free(m->needed[i]);
    free(m->rpath);
    free(m->runpath);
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

static char *str_at(const unsigned char *base, size_t base_size, size_t off)
{
    size_t max_len;
    const char *s;
    size_t len;

    if (!base || off >= base_size)
        return NULL;
    max_len = base_size - off;
    s = (const char *)(base + off);
    len = strnlen(s, max_len);
    if (len == max_len)
        return NULL;
    return dup_range(s, len);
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

static int add_version_name(elf_meta *m, const char *name)
{
    char needle[256];
    size_t cur;
    size_t nlen;
    int found = 0;
    const char *p;

    if (!name || !name[0])
        return 0;
    nlen = strlen(name);
    if (nlen >= sizeof(needle))
        nlen = sizeof(needle) - 1;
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
        return 0;
    if (cur) {
        memcpy(m->versions + cur, ", ", 2);
        cur += 2;
    }
    memcpy(m->versions + cur, needle, nlen);
    m->versions[cur + nlen] = '\0';
    return 1;
}

static const Elf64_Shdr *section_at(const unsigned char *data, size_t size,
                                    const Elf64_Ehdr *eh, size_t idx,
                                    const Elf64_Shdr **sh_table)
{
    if (!*sh_table) {
        if (eh->e_shoff == 0 || eh->e_shentsize < sizeof(Elf64_Shdr) ||
            eh->e_shnum == 0)
            return NULL;
        if (eh->e_shoff > size ||
            (uint64_t)eh->e_shnum * eh->e_shentsize > size - eh->e_shoff)
            return NULL;
        *sh_table = (const Elf64_Shdr *)(data + eh->e_shoff);
    }
    if ((uint64_t)idx * eh->e_shentsize + sizeof(Elf64_Shdr) >
        (uint64_t)eh->e_shnum * eh->e_shentsize)
        return NULL;
    return (const Elf64_Shdr *)((const unsigned char *)(*sh_table) +
                                idx * eh->e_shentsize);
}

static int parse_elf_meta(const char *path, elf_meta *m)
{
    elf_image img;
    const Elf64_Ehdr *eh;
    const Elf64_Shdr *sh_table = NULL;
    const Elf64_Shdr *dynsym_sh = NULL;
    const Elf64_Shdr *dynamic_sh = NULL;
    const Elf64_Shdr *verneed_sh = NULL;
    size_t i;
    int ok = 0;

    memset(m, 0, sizeof(*m));
    if (!image_open(path, &img))
        return 0;
    if (img.size < sizeof(Elf64_Ehdr))
        goto done;
    eh = (const Elf64_Ehdr *)img.data;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_ident[EI_DATA] != ELFDATA2LSB ||
        eh->e_shoff == 0 || eh->e_shentsize < sizeof(Elf64_Shdr) ||
        eh->e_shnum == 0)
        goto done;
    if (eh->e_shoff > img.size ||
        (uint64_t)eh->e_shnum * eh->e_shentsize > img.size - eh->e_shoff)
        goto done;

    for (i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *sh = section_at(img.data, img.size, eh, i,
                                          &sh_table);
        if (!sh)
            break;
        if (sh->sh_type == SHT_DYNSYM && !dynsym_sh)
            dynsym_sh = sh;
        else if (sh->sh_type == SHT_DYNAMIC && !dynamic_sh)
            dynamic_sh = sh;
        else if ((uint32_t)sh->sh_type == SHT_GNU_verneed && !verneed_sh)
            verneed_sh = sh;
    }

    if (dynsym_sh) {
        size_t ent = dynsym_sh->sh_entsize;
        size_t count;
        if (ent < sizeof(Elf64_Sym) || dynsym_sh->sh_offset > img.size ||
            dynsym_sh->sh_size > img.size - dynsym_sh->sh_offset)
            goto done;
        count = dynsym_sh->sh_size / ent;
        for (i = 0; i < count; i++) {
            const Elf64_Sym *sym =
                (const Elf64_Sym *)(img.data + dynsym_sh->sh_offset +
                                    i * ent);
            if (ELF64_ST_TYPE(sym->st_info) == STT_GNU_IFUNC &&
                sym->st_shndx != SHN_UNDEF)
                m->has_ifunc = 1;
        }
    }

    if (dynamic_sh) {
        const Elf64_Shdr *str_sh = NULL;
        const unsigned char *strtab = NULL;
        size_t strsize = 0;
        size_t ent;
        size_t count;

        if (dynamic_sh->sh_link < eh->e_shnum)
            str_sh = section_at(img.data, img.size, eh, dynamic_sh->sh_link,
                                &sh_table);
        if (str_sh && str_sh->sh_offset <= img.size &&
            str_sh->sh_size <= img.size - str_sh->sh_offset) {
            strtab = img.data + str_sh->sh_offset;
            strsize = str_sh->sh_size;
        }
        ent = dynamic_sh->sh_entsize;
        if (ent < sizeof(Elf64_Dyn) || dynamic_sh->sh_offset > img.size ||
            dynamic_sh->sh_size > img.size - dynamic_sh->sh_offset)
            goto done;
        count = dynamic_sh->sh_size / ent;
        for (i = 0; i < count; i++) {
            const Elf64_Dyn *dyn =
                (const Elf64_Dyn *)(img.data + dynamic_sh->sh_offset +
                                    i * ent);
            if (dyn->d_tag == DT_NULL)
                break;
            if (!strtab)
                continue;
            if (dyn->d_tag == DT_NEEDED) {
                if (m->needed_count < ELF_MAX_NEEDED) {
                    char *s = str_at(strtab, strsize,
                                     (size_t)dyn->d_un.d_val);
                    if (s)
                        m->needed[m->needed_count++] = s;
                }
            } else if (dyn->d_tag == DT_BIND_NOW) {
                m->has_bind_now = 1;
            } else if (dyn->d_tag == DT_FLAGS &&
                       (dyn->d_un.d_val & DF_BIND_NOW)) {
                m->has_bind_now = 1;
            } else if (dyn->d_tag == DT_FLAGS_1 &&
                       (dyn->d_un.d_val & DF_1_NOW)) {
                m->has_bind_now = 1;
            } else if (dyn->d_tag == DT_RPATH && !m->rpath) {
                m->rpath = str_at(strtab, strsize, (size_t)dyn->d_un.d_val);
            } else if (dyn->d_tag == DT_RUNPATH && !m->runpath) {
                m->runpath = str_at(strtab, strsize, (size_t)dyn->d_un.d_val);
            }
        }
    }

    if (verneed_sh) {
        const Elf64_Shdr *str_sh = NULL;
        const unsigned char *strtab = NULL;
        size_t strsize = 0;
        size_t off = 0;

        if (verneed_sh->sh_link < eh->e_shnum)
            str_sh = section_at(img.data, img.size, eh, verneed_sh->sh_link,
                                &sh_table);
        if (str_sh && str_sh->sh_offset <= img.size &&
            str_sh->sh_size <= img.size - str_sh->sh_offset) {
            strtab = img.data + str_sh->sh_offset;
            strsize = str_sh->sh_size;
        }
        if (!strtab || verneed_sh->sh_offset > img.size ||
            verneed_sh->sh_size > img.size - verneed_sh->sh_offset)
            goto done;
        {
            const unsigned char *sec = img.data + verneed_sh->sh_offset;
            size_t sec_size = verneed_sh->sh_size;
            int guard = 0;
            while (off + sizeof(Elf64_Verneed) <= sec_size && guard++ < 4096) {
                const Elf64_Verneed *vn =
                    (const Elf64_Verneed *)(sec + off);
                size_t aux_off = off + vn->vn_aux;
                unsigned j;
                if (vn->vn_cnt > 1024)
                    break;
                for (j = 0; j < vn->vn_cnt; j++) {
                    const Elf64_Vernaux *aux;
                    char *name;
                    if (aux_off < off ||
                        aux_off + sizeof(Elf64_Vernaux) > sec_size)
                        break;
                    aux = (const Elf64_Vernaux *)(sec + aux_off);
                    name = str_at(strtab, strsize, (size_t)aux->vna_name);
                    if (name) {
                        add_version_name(m, name);
                        free(name);
                    }
                    if (!aux->vna_next)
                        break;
                    aux_off += aux->vna_next;
                }
                if (!vn->vn_next)
                    break;
                off += vn->vn_next;
            }
        }
    }

    m->valid = 1;
    ok = 1;

done:
    image_close(&img);
    if (!ok)
        meta_free(m);
    return ok;
}

static int elf_headers_ok(const elf_image *img, const Elf64_Ehdr **out_eh)
{
    const Elf64_Ehdr *eh;

    if (img->size < sizeof(Elf64_Ehdr))
        return 0;
    eh = (const Elf64_Ehdr *)img->data;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_ident[EI_DATA] != ELFDATA2LSB ||
        eh->e_shoff == 0 || eh->e_shentsize < sizeof(Elf64_Shdr) ||
        eh->e_shnum == 0)
        return 0;
    if (eh->e_shoff > img->size ||
        (uint64_t)eh->e_shnum * eh->e_shentsize > img->size - eh->e_shoff)
        return 0;
    *out_eh = eh;
    return 1;
}

int weft_loader_elf_visit_ifuncs(const char *path, weft_elf_ifunc_fn fn,
                                 void *user)
{
    elf_image img;
    const Elf64_Ehdr *eh;
    const Elf64_Shdr *sh_table = NULL;
    const Elf64_Shdr *dynsym_sh = NULL;
    const Elf64_Shdr *str_sh = NULL;
    const unsigned char *strtab = NULL;
    size_t strsize = 0;
    size_t i;
    int ok = 0;

    if (!fn || !path || !path[0] || !image_open(path, &img))
        return 0;
    if (!elf_headers_ok(&img, &eh))
        goto done;
    for (i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *sh = section_at(img.data, img.size, eh, i,
                                          &sh_table);
        if (!sh)
            break;
        if (sh->sh_type == SHT_DYNSYM) {
            dynsym_sh = sh;
            break;
        }
    }
    if (!dynsym_sh || dynsym_sh->sh_link >= eh->e_shnum)
        goto done;
    str_sh = section_at(img.data, img.size, eh, dynsym_sh->sh_link,
                        &sh_table);
    if (!str_sh || str_sh->sh_offset > img.size ||
        str_sh->sh_size > img.size - str_sh->sh_offset)
        goto done;
    strtab = img.data + str_sh->sh_offset;
    strsize = str_sh->sh_size;
    {
        size_t ent = dynsym_sh->sh_entsize;
        size_t count;
        if (ent < sizeof(Elf64_Sym) || dynsym_sh->sh_offset > img.size ||
            dynsym_sh->sh_size > img.size - dynsym_sh->sh_offset)
            goto done;
        count = dynsym_sh->sh_size / ent;
        for (i = 0; i < count; i++) {
            const Elf64_Sym *sym =
                (const Elf64_Sym *)(img.data + dynsym_sh->sh_offset +
                                    i * ent);
            char *name;
            if (ELF64_ST_TYPE(sym->st_info) != STT_GNU_IFUNC ||
                sym->st_shndx == SHN_UNDEF)
                continue;
            name = str_at(strtab, strsize, (size_t)sym->st_name);
            if (!name)
                continue;
            fn(name, sym->st_value, user);
            free(name);
        }
    }
    ok = 1;

done:
    image_close(&img);
    return ok;
}

int weft_loader_elf_visit_reloc_slots(const char *path, weft_elf_slot_fn fn,
                                      void *user)
{
    elf_image img;
    const Elf64_Ehdr *eh;
    const Elf64_Shdr *sh_table = NULL;
    size_t i;
    int ok = 0;

    if (!fn || !path || !path[0] || !image_open(path, &img))
        return 0;
    if (!elf_headers_ok(&img, &eh))
        goto done;
    for (i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *sh = section_at(img.data, img.size, eh, i,
                                          &sh_table);
        const Elf64_Shdr *dynsym_sh;
        const Elf64_Shdr *str_sh;
        const unsigned char *strtab;
        size_t strsize;
        size_t ent;
        size_t count;
        size_t j;

        if (!sh)
            break;
        if (sh->sh_type != SHT_RELA)
            continue;
        if (sh->sh_link >= eh->e_shnum)
            continue;
        dynsym_sh = section_at(img.data, img.size, eh, sh->sh_link,
                               &sh_table);
        if (!dynsym_sh || dynsym_sh->sh_type != SHT_DYNSYM ||
            dynsym_sh->sh_link >= eh->e_shnum ||
            dynsym_sh->sh_offset > img.size ||
            dynsym_sh->sh_size > img.size - dynsym_sh->sh_offset)
            continue;
        str_sh = section_at(img.data, img.size, eh, dynsym_sh->sh_link,
                            &sh_table);
        if (!str_sh || str_sh->sh_offset > img.size ||
            str_sh->sh_size > img.size - str_sh->sh_offset)
            continue;
        strtab = img.data + str_sh->sh_offset;
        strsize = str_sh->sh_size;
        ent = sh->sh_entsize;
        if (ent < sizeof(Elf64_Rela) || sh->sh_offset > img.size ||
            sh->sh_size > img.size - sh->sh_offset)
            continue;
        count = sh->sh_size / ent;
        for (j = 0; j < count; j++) {
            const Elf64_Rela *rel =
                (const Elf64_Rela *)(img.data + sh->sh_offset + j * ent);
            int type = (int)ELF64_R_TYPE(rel->r_info);
            size_t symidx = (size_t)ELF64_R_SYM(rel->r_info);
            const Elf64_Sym *sym;
            char *name;

            if (type != R_X86_64_JUMP_SLOT && type != R_X86_64_GLOB_DAT &&
                type != R_X86_64_64)
                continue;
            if (dynsym_sh->sh_entsize < sizeof(Elf64_Sym) ||
                symidx >= dynsym_sh->sh_size / dynsym_sh->sh_entsize)
                continue;
            sym = (const Elf64_Sym *)(img.data + dynsym_sh->sh_offset +
                                      symidx * dynsym_sh->sh_entsize);
            name = str_at(strtab, strsize, (size_t)sym->st_name);
            if (!name)
                continue;
            fn(name, rel->r_offset, (int64_t)rel->r_addend, type, user);
            free(name);
        }
    }
    ok = 1;

done:
    image_close(&img);
    return ok;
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
            /* Search next '$' occurrence. */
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

/* Search one colon-separated directory list (already expanding $ORIGIN) for
 * needed. Writes candidate path and returns 1 if readable. */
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
    int result = 0;

    if (!path || !path[0] || !parse_elf_meta(path, &m))
        return 0;
    result = m.has_bind_now;
    meta_free(&m);
    return result;
}

static int graph_scan(const char *path, const char *library_paths,
                      char visited[ELF_MAX_VISITED][PATH_MAX],
                      size_t *visited_count, int depth)
{
    elf_meta m;
    char canon[PATH_MAX];
    char origin[PATH_MAX];
    size_t i;
    int result = 0;

    if (!path || !path[0] || depth > ELF_MAX_DEPTH)
        return 0;
    if (!realpath(path, canon))
        snprintf(canon, sizeof(canon), "%s", path);
    for (i = 0; i < *visited_count; i++) {
        if (strcmp(visited[i], canon) == 0)
            return 0;
    }
    if (*visited_count >= ELF_MAX_VISITED)
        return 0;
    snprintf(visited[*visited_count], PATH_MAX, "%s", canon);
    (*visited_count)++;

    if (!parse_elf_meta(canon, &m))
        return 0;
    if (m.has_ifunc) {
        meta_free(&m);
        return 1;
    }
    origin_dir(canon, origin, sizeof(origin));

    for (i = 0; i < m.needed_count && !result; i++) {
        const char *needed = m.needed[i];
        char cand[PATH_MAX];

        if (strchr(needed, '/')) {
            char expanded[PATH_MAX];
            if (!expand_origin(needed, origin, expanded, sizeof(expanded)))
                continue;
            if (access(expanded, R_OK) != 0)
                continue;
            result = graph_scan(expanded, library_paths, visited,
                                visited_count, depth + 1);
            continue;
        }
        if (search_path_list(m.rpath, needed, origin, cand, sizeof(cand))) {
            result = graph_scan(cand, library_paths, visited, visited_count,
                                depth + 1);
            continue;
        }
        if (search_path_list(m.runpath, needed, origin, cand, sizeof(cand))) {
            result = graph_scan(cand, library_paths, visited, visited_count,
                                depth + 1);
            continue;
        }
        if (search_path_list(library_paths, needed, origin, cand,
                             sizeof(cand))) {
            result = graph_scan(cand, library_paths, visited, visited_count,
                                depth + 1);
            continue;
        }
        /* Fall back to $ORIGIN even if the DSO did not spell it out, so the
         * diagnostics still inspect co-located dependencies. */
        if (origin[0]) {
            int n = snprintf(cand, sizeof(cand), "%s/%s", origin, needed);
            if (n > 0 && (size_t)n < sizeof(cand) &&
                access(cand, R_OK) == 0)
                result = graph_scan(cand, library_paths, visited,
                                    visited_count, depth + 1);
        }
    }
    meta_free(&m);
    return result;
}

int weft_loader_elf_graph_has_ifunc(const char *path,
                                    const char *library_paths)
{
    char visited[ELF_MAX_VISITED][PATH_MAX];
    size_t visited_count = 0;

    return graph_scan(path, library_paths, visited, &visited_count, 0);
}

int weft_loader_elf_required_versions(const char *path, char *out,
                                      size_t outlen)
{
    elf_meta m;
    int result = 0;

    if (!out || outlen == 0)
        return 0;
    out[0] = '\0';
    if (!path || !path[0])
        return 0;
    if (!parse_elf_meta(path, &m))
        return 0;
    if (m.versions[0]) {
        snprintf(out, outlen, "%s", m.versions);
        result = out[0] != '\0';
    }
    meta_free(&m);
    return result;
}
