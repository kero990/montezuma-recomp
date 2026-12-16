/* eh32.h - guest MSVC C++ exception dispatch (see eh32.c). */
#ifndef EH32_H
#define EH32_H

#include <stdint.h>
#include "recomp_types.h"   /* recomp_ehframe_t, recomp_eh_jump_hook */

/* RaiseException(0xE06D7363, 1, n, args): dispatch a guest C++ throw.
 * n = number of ExceptionInformation words, args = guest VA of the array.
 * Returns 1 if a guest frame caught it and resumed the lifted body; the
 * caller must then NOT terminate the process. 0 = uncaught. */
int native32_cxx_raise(uint32_t n, uint32_t args);

/* recomp_eh_jump_hook implementation: resume a guest handler's continuation
 * inside a lifted body (longjmps there; returns 0 if va is not one). */
int recomp_eh_jump(uint32_t va);

/* Look up the EH frame with guest ebp `ebp` whose body continues at `va`. */
recomp_ehframe_t* recomp_eh_find(uint32_t va, uint32_t ebp);

/* Initialise trace flag. The jump hook itself is installed by main.c. */
void eh32_init(void);

#endif /* EH32_H */
