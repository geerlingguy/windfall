// SPDX-License-Identifier: MIT
// Prints what the renderer says about the arguments of functions, in the format of test_app_reflection.m, to compare
// with what Apple's Metal said (app_reflection.txt). Usage: test_app_reflection NAME=FILE.air...
#include "air_metal.h"
#include "malum_app_proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const struct ma_node *node;
static const char *names;
static uint32_t nodes;

static void show_type(uint32_t i, int depth);
static void show_members(uint32_t i, int depth) {
    for (; i; i = node[i].next) {
        const struct ma_node *m = &node[i];
        printf("%*s.%s offset %u index %u type %u", depth * 2, "", names + m->name, m->offset, m->index, m->type);
        show_type(i, depth + 1);
    }
}
static void show_type(uint32_t i, int depth) {
    const struct ma_node *n = &node[i], *c = &node[n->child];
    if (i >= nodes || n->child >= nodes) exit(2);
    if (n->type == 1 && n->child) printf(" struct\n"), show_members(n->child, depth);
    else if (n->type == 2) {
        printf(" array of %u, stride %u, index stride %u, type %u", n->count, n->stride, n->index_stride, c->type);
        show_type(n->child, depth);
    } else if (n->type == 60) {
        printf(" pointer access %u align %u size %u set %u, type %u", n->access, n->align, n->size, n->argument_buffer, c->type);
        show_type(n->child, depth);
    } else if (n->type == 58) {
        printf(" texture type %u data %u access %u depth %u\n", n->texture_type, n->texture_data, n->access, n->depth);
    } else printf("\n");
}
static int by_kind(const void *a, const void *b) {
    const struct ma_node *x = &node[*(const uint32_t *)a], *y = &node[*(const uint32_t *)b];
    return (int)(x->kind * 1000 + x->index) - (int)(y->kind * 1000 + y->index);
}
int main(int argc, char **argv) {
    static uint32_t list[1000];
    static char code[1 << 20], why[500];
    for (int a = 1; a < argc; a++) {
        char *path = strchr(argv[a], '=');
        if (!path) return 2;
        *path++ = 0;
        FILE *f = fopen(path, "rb");
        size_t len = f ? fread(code, 1, sizeof code, f) : 0, size = 0;
        void *r = NULL;
        if (f) fclose(f);
        if (rwa_module_reflect(code, len, NULL, &r, &size, why, sizeof why)) return fprintf(stderr, "%s: %s\n", path, why), 1;
        const struct ma_reflected *h = r;
        node = (const struct ma_node *)(h + 1);
        nodes = h->nodes;
        names = (const char *)(node + nodes);
        if (size != sizeof *h + nodes * sizeof *node + h->names) return fprintf(stderr, "%s: a wrong length\n", path), 1;
        int n = 0;
        for (uint32_t i = node[0].next; i && n < 1000; i = node[i].next)
            if (node[i].kind != 0xffff) list[n++] = i;
        qsort(list, (size_t)n, sizeof *list, by_kind);
        printf("%s\n", argv[a]);
        for (int k = 0; k < n; k++) {
            const struct ma_node *b = &node[list[k]];
            printf(" %s kind %u index %u access %u used %u argument 1", names + b->name, b->kind, b->index, b->access, b->used);
            if (b->kind == 0) {
                printf(" align %u size %u type %u ->", b->align, b->size, node[b->child].type);
                show_type(list[k], 2);
                uint32_t members = 0;
                if (node[b->child].type == 1)
                    for (uint32_t i = node[b->child].child; i; i = node[i].next) members++;
                if (members) printf("  struct, %u members\n", members);
            } else if (b->kind == 1) printf(" align %u size %u\n", b->align, b->size);
            else if (b->kind == 2) printf(" type %u data %u depth %u array %u\n", b->texture_type, b->texture_data, b->depth, b->count);
            else printf("\n");
        }
        free(r);
    }
    return 0;
}
