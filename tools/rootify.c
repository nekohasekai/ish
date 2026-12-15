#include "root.h"

#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char *argv[]) {
    bool export = strncmp(basename(argv[0]), "un", 2) == 0;
    if (argc != 3) {
        fprintf(stderr, "wrong number of arguments\n");
        if (export) {
            fprintf(stderr, "usage: %s <root> <rootfs.tar.gz>\n", argv[0]);
        } else {
            fprintf(stderr, "usage: %s <rootfs.tar.gz> <root>\n", argv[0]);
        }
        return 1;
    }
    char *error = NULL;
    bool ok = export ? root_export(argv[1], argv[2], (struct root_progress){0}, &error)
                     : root_import(argv[1], argv[2], (struct root_progress){0}, &error);
    if (!ok) {
        fprintf(stderr, "%s\n", error);
        free(error);
        return 1;
    }
    return 0;
}
