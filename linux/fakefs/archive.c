#include <removefile.h>
#include <stdlib.h>
#include "root.h"
#include "tools/fakefs.h"

static bool finish(bool done, struct fakefsify_error *failure, char **error) {
    if (done)
        return true;
    if (failure->type == ERR_CANCELLED) {
        free(failure->message);
        failure->message = NULL;
    }
    *error = failure->message;
    return false;
}

bool root_import(const char *archive, const char *root, struct root_progress progress, char **error) {
    struct fakefsify_error failure;
    bool done = fakefs_import(archive, root, &failure, (struct progress) {progress.cookie, progress.callback});
    if (!done)
        removefile(root, NULL, REMOVEFILE_RECURSIVE);
    return finish(done, &failure, error);
}

bool root_export(const char *root, const char *archive, struct root_progress progress, char **error) {
    struct fakefsify_error failure;
    bool done = fakefs_export(root, archive, &failure, (struct progress) {progress.cookie, progress.callback});
    return finish(done, &failure, error);
}
