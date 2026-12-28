#define _GNU_SOURCE
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#define EXT4_IOC_RESIZE_FS _IOW('f', 16, uint64_t)
int main(int argc, char **argv) {
    const char *path = argc > 1 ? argv[1] : "/";
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open mountpoint"); return 1; }
    uint64_t blocks = 0;
    if (argc > 2) {
        blocks = strtoull(argv[2], NULL, 0);
    } else {
        int bfd = open("/dev/loop0", O_RDONLY);
        if (bfd < 0) { perror("open /dev/loop0"); return 1; }
        uint64_t bytes = 0;
        if (ioctl(bfd, BLKGETSIZE64, &bytes) < 0) { perror("BLKGETSIZE64"); return 1; }
        close(bfd);
        blocks = bytes / 4096;
    }
    printf("resizing %s to %llu 4K blocks\n", path, (unsigned long long)blocks);
    if (ioctl(fd, EXT4_IOC_RESIZE_FS, &blocks) < 0) {
        fprintf(stderr, "ioctl EXT4_IOC_RESIZE_FS failed: %s\n", strerror(errno));
        return 1;
    }
    printf("resize ioctl OK\n");
    close(fd);
    return 0;
}