#include "fsops.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"

#define TREE_PATH_MAX 512
#define TREE_DEPTH_MAX 24

/* `path` is one shared buffer that grows and shrinks with the descent, so the
   recursion costs next to no stack. */
static int remove_dir(char *path, size_t cap, int depth)
{
    if (depth > TREE_DEPTH_MAX) {
        errno = ELOOP;
        return -1;
    }
    size_t base = strlen(path);
    for (;;) {
        /* re-open for every entry: deleting while iterating is undefined on FAT */
        DIR *d = opendir(path);
        if (!d) return -1;
        struct dirent *e;
        bool found = false, fits = true;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            fits = base + 1 + strlen(e->d_name) < cap;
            if (fits) {
                path[base] = '/';
                strcpy(path + base + 1, e->d_name);
            }
            found = true;
            break;
        }
        closedir(d);
        if (!found) return rmdir(path);
        if (!fits) {
            errno = ENAMETOOLONG;
            return -1;
        }
        struct stat st;
        int rc = stat(path, &st);
        if (rc == 0) rc = S_ISDIR(st.st_mode) ? remove_dir(path, cap, depth + 1) : unlink(path);
        path[base] = 0;
        if (rc != 0) return -1;
    }
}

int fs_remove_tree(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    char *buf = (char *)heap_caps_malloc_prefer(TREE_PATH_MAX, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    if (!buf) {
        errno = ENOMEM;
        return -1;
    }
    strlcpy(buf, path, TREE_PATH_MAX);
    int rc = remove_dir(buf, TREE_PATH_MAX, 0);
    int e = errno;
    free(buf);
    errno = e;
    return rc;
}
