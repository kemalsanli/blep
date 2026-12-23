/* blep - library: the owner's own file server, as a page of packages.

   blep keeps the address of one file server that the owner names. The page
   /library shows its folders and packages, on the TV as well, and each
   package has an Install button. blep comes without any address, and shows
   nothing but what that one server lists.

   Copyright (C) 2026 Kemal Sanlı
   SPDX-License-Identifier: GPL-3.0-or-later  */

#ifndef BLEP_LIBRARY_H
#define BLEP_LIBRARY_H

#include <stddef.h>

#include "title.h"
#include "util.h"

#define LIBRARY_NAME_MAX 64

/* Loads the saved address. */
void library_init(void);

/* The setting as JSON members, for GET /api/library. */
void library_json(sbuf_t *sb);

/* Copies the name; "" when there is no address. */
void library_name(char out[LIBRARY_NAME_MAX]);

/* Asks the server at url for its list, and keeps the address when that
   worked; an empty url removes it. A missing http:// is added; an empty name
   becomes the server's. *folders and *packages: how many are in the list.
   Returns 0, or the HTTP status to refuse with and the reason in err. */
int library_set(const char *url, const char *name, int *folders,
                int *packages, char *err, size_t errsz);

/* The list of one folder as JSON; path is one that an earlier list gave, or
   "" for the first. Returns 0 with the text in *json (free it), or the HTTP
   status to refuse with and the reason in err. */
int library_list(const char *path, char **json, size_t *len, char *err,
                 size_t errsz);

/* What the package at url says of itself; url must be on the file server.
   Returns 0 with *t set (free t->icon), LIBRARY_SILENT when it could not be
   read or says nothing, or another status as library_list does. */
#define LIBRARY_SILENT 1
int library_title(const char *url, int want_icon, title_t *t, char *err,
                  size_t errsz);

#endif
