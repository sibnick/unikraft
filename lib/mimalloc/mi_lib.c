/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 */

/*
 * Single-TU build of the vendored mimalloc library (library mode: no
 * libc override; MI_MALLOC_OVERRIDE is deliberately undefined). The
 * amalgamated upstream `src/static.c` pulls in every C file including
 * the unikraft prim selected by the prim.c port patch. [Ticket
 * 26eb5c4d50]
 */

#include <static.c>
