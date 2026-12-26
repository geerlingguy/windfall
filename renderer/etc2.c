/*
 * SPDX-License-Identifier: MIT
 * Mesa's ETC2 and EAC decoder: up to Mesa 26.3 it is part of the OpenGL state tracker, which this build leaves out.
 */
#include "main/texcompress_etc.c"

float _mesa_ubyte_to_float_color_tab[256]; /* only for its texel fetches, which nothing calls */
