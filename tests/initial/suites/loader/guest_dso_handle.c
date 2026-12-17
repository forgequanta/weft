/*
 * Toolchain compatibility helper for the loader suite guest fixtures.
 *
 * zig cc -shared on x86_64-linux-gnu does not link a crtbegin object that
 * defines the hidden __dso_handle symbol expected by glibc's atexit()
 * wrapper, leaving the DSO with a broken zero-based reference. Providing the
 * standard hidden self-pointer definition lets __cxa_atexit receive a valid
 * DSO handle so the engine can associate the callback with this ELF and run
 * it on dlclose (per-ELF cleanup list).
 */
__attribute__((visibility("hidden"))) void *__dso_handle = &__dso_handle;
