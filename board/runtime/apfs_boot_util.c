// SPDX-License-Identifier: MIT
// Q8B mounts the read-only system image and its independent writable Data
// volume in XNU. Both mount -P phases must see the actual mounted pair.
#include <sys/param.h>
#include <sys/mount.h>
#include <err.h>
#include <string.h>
#include <sysexits.h>

static void check_volume(const char *path, int read_only, struct statfs *volume)
{
    if (statfs(path, volume) < 0)
        err(EX_OSERR, "statfs %s", path);
    if (strcmp(volume->f_fstypename, "apfs") || strcmp(volume->f_mntonname, path))
        errx(EX_UNAVAILABLE, "expected APFS mount at %s", path);
    if (!!(volume->f_flags & MNT_RDONLY) != read_only)
        errx(EX_CONFIG, "unexpected mount flags for %s", path);
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "1") && strcmp(argv[1], "2")))
        return EX_USAGE;

    struct statfs system, data;
    check_volume("/", 1, &system);
    check_volume("/System/Volumes/Data", 0, &data);
    if (!memcmp(&system.f_fsid, &data.f_fsid, sizeof(data.f_fsid)))
        errx(EX_CONFIG, "System and Data must be separate volumes");
    return EX_OK;
}
