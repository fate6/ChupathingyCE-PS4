/*
HOST_POSIX_COMPAT.H

What the platform layer's posix_*.c files (compiled into the PS4 host, as
into Android's) take from Linux and the PS4's C library lacks. Included
before each of them by the eboot's build.
*/

#ifndef __HALO_PS4_HOST_POSIX_COMPAT_H
#define __HALO_PS4_HOST_POSIX_COMPAT_H

#include <sys/socket.h>

/* (sockets are not inherited by anything on the PS4, and the only
non-blocking one asked for at creation is Discord's, which a console has
not) */
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0
#endif

#endif
