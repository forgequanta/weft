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
 * STT_GNU_IFUNC symbol; 0 if none/non-guest; negative on parse/limit error. */
int weft_loader_elf_graph_has_ifunc(const char *path,
                                    const char *library_paths);

/* Returns 1 if the ELF requests eager binding (DF_BIND_NOW / DF_1_NOW /
 * DT_BIND_NOW), 0 if not/non-guest, negative on parse/limit error. */
int weft_loader_elf_has_bind_now(const char *path);

/* Collects the DT_SONAME name from a guest ELF. Returns 1 when a non-empty
 * soname was written, 0 when the guest ELF has none or is non-guest, negative
 * on parse/limit error. */
int weft_loader_elf_soname(const char *path, char *out, size_t outlen);

/* Collects required symbol version names (DT_VERNEED) from the ELF file into
 * out as a comma-separated list. Returns 1 when at least one version name was
 * written, 0 when none/non-guest, negative on parse/limit error. */
int weft_loader_elf_required_versions(const char *path, char *out,
                                      size_t outlen);

/* Visit STT_GNU_IFUNC definitions in the ELF dynamic symbol table. Returns 1
 * success, 0 non-guest ELF, negative on malformed/over-limit ELF. */
typedef void (*weft_elf_ifunc_fn)(const char *name, uint64_t st_value,
                                  void *user);
int weft_loader_elf_visit_ifuncs(const char *path, weft_elf_ifunc_fn fn,
                                 void *user);

/* Validate that [vaddr, vaddr+size) lies inside an ELF PT_LOAD segment. */
int weft_loader_elf_validate_range(const char *path, uint64_t vaddr,
                                   uint64_t size);

/* Compute expected slot values for an IFUNC relocation.  IRELATIVE carries
 * the resolver in addend already (old=resolver,new=impl); symbol relocations
 * apply the relocation addend to both (old=resolver+addend,new=impl+addend). */
void weft_loader_ifunc_patch_values(int is_irelative, uint64_t resolver,
                                    uint64_t impl, int64_t addend,
                                    uint64_t *out_old, uint64_t *out_new);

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
