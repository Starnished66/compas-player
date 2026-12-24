#pragma once

/* Our environment, for posix_spawn(). The R1 toolchain's unistd.h does not declare it. */
extern char ** environ;
