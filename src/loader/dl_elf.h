#ifndef WEFT_DL_ELF_H
#define WEFT_DL_ELF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Small read-only ELF64 diagnostics used by the public loader integration
 * (task 5.7). All helpers are pure, thread-safe, never write to stdout/stderr
 * and never abort on malformed files.
 */

/* Returns 1 if path or any emulated dependency reachable through DT_NEEDED /
 * DT_RPATH / DT_RUNPATH ($ORIGIN expanded) or library_paths defines an
 * STT_GNU_IFUNC symbol. Used to route RTLD_NOW loads containing IFUNC through
 * the engine's lazy PLT resolver until box64 resolves IFUNC eagerly. */
int weft_loader_elf_graph_has_ifunc(const char *path,
                                    const char *library_paths);

/* Returns 1 if the ELF requests eager binding (DF_BIND_NOW / DF_1_NOW /
 * DT_BIND_NOW). */
int weft_loader_elf_has_bind_now(const char *path);

/* Collects required symbol version names (DT_VERNEED / .gnu.version_r) from
 * the ELF file into out as a comma-separated list. Returns 1 when at least one
 * version name was written, 0 otherwise. */
int weft_loader_elf_required_versions(const char *path, char *out,
                                      size_t outlen);

/* Visit STT_GNU_IFUNC definitions in the ELF dynamic symbol table. */
typedef void (*weft_elf_ifunc_fn)(const char *name, uint64_t st_value,
                                  void *user);
int weft_loader_elf_visit_ifuncs(const char *path, weft_elf_ifunc_fn fn,
                                 void *user);

/* Visit dynamic relocation slots (R_X86_64_JUMP_SLOT / GLOB_DAT / 64) that
 * reference a named symbol. r_offset is the ELF virtual address of the slot
 * and addend is the relocation addend. */
typedef void (*weft_elf_slot_fn)(const char *name, uint64_t r_offset,
                                 int64_t addend, int reloc_type, void *user);
int weft_loader_elf_visit_reloc_slots(const char *path, weft_elf_slot_fn fn,
                                      void *user);

#ifdef __cplusplus
}
#endif

#endif /* WEFT_DL_ELF_H */
