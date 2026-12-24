/* blep - tile: tiles for blep's pages in the console's Media tab.

   A tile is an entry of the home screen that opens a link in the
   console's browser: a folder under /user/app with a param.json and an
   icon, which the console's installer then registers. It is removed on the
   home screen like any other app. Made only when someone asks for one.

   The same as ps5-shortcut-payload-creator does with a payload of its own
   (https://github.com/kemalsanli/ps5-shortcut-payload-creator).

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_TILE_H
#define BLEP_TILE_H

#include <stddef.h>

enum {
  TILE_BLEP,               /* blep's own page */
  TILE_LIBRARY             /* the owner's file server (library.h) */
};

/* The port the tiles open; before the server starts. */
void tile_init(int port);

/* 1 when the tile's files are there, as this version writes them. name is
   what the home screen shows under it. */
int tile_added(int which, const char *name);

/* Adds the tile, or brings an older one up to date. Returns 0, or -1 with
   the reason in err. */
int tile_add(int which, const char *name, char *err, size_t errsz);

#endif
