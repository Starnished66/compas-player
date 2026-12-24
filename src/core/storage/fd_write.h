#ifndef COMPAS_FD_WRITE_H
#define COMPAS_FD_WRITE_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <unistd.h>

/* Writes all size bytes, continuing after short writes and signals. False when the descriptor stops taking data. */
static inline bool fd_write_all(int fd, const void * data, size_t size) {
    const char * bytes = data;
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, bytes + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += (size_t) n;
    }
    return true;
}

#endif
