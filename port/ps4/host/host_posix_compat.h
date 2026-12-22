/*
HOST_POSIX_COMPAT.H

What the platform layer's posix_*.c files (compiled into the PS4 host, as
into Android's) take from Linux and the PS4's C library lacks. Included
before each of them by the eboot's build.
*/

#ifndef __HALO_PS4_HOST_POSIX_COMPAT_H
#define __HALO_PS4_HOST_POSIX_COMPAT_H

#include <sys/socket.h>

/* The PS4's libkernel sockets use BSD addresses (a length byte at offset 0,
the family at offset 1), whereas the game's Winsock layer uses the Windows
layout (family at offset 0). posix_net.c converts at the boundary when
HALO_SOCKADDR_LEN is set. Its socket entry points also have no
SOCK_CLOEXEC/SOCK_NONBLOCK flags or accept4; plain socket()/accept() is used. */
#define HALO_SOCKADDR_LEN 1
#define HALO_NO_SOCKET_FLAGS 1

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
