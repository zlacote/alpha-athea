/*
 * Error numbers of Linux, the same on every architecture Ayana knows. The
 * runtime has no libc; the prefix keeps them apart from <errno.h> in tests.
 */
#ifndef AYANA_ERRNO_H
#define AYANA_ERRNO_H

#define E_PERM         1
#define E_NOENT        2
#define E_SRCH         3
#define E_INTR         4
#define E_IO           5
#define E_2BIG         7
#define E_NOEXEC       8
#define E_BADF         9
#define E_CHILD        10
#define E_AGAIN        11
#define E_NOMEM        12
#define E_ACCES        13
#define E_FAULT        14
#define E_BUSY         16
#define E_EXIST        17
#define E_XDEV         18
#define E_NODEV        19
#define E_NOTDIR       20
#define E_ISDIR        21
#define E_INVAL        22
#define E_MFILE        24
#define E_NOSPC        28
#define E_ROFS         30
#define E_PIPE         32
#define E_RANGE        34
#define E_NAMETOOLONG  36
#define E_NOSYS        38
#define E_LOOP         40
#define E_NODATA       61
#define E_MSGSIZE      90
#define E_NOPROTOOPT   92
#define E_OPNOTSUPP    95
#define E_ADDRNOTAVAIL 99
#define E_NETUNREACH   101
#define E_TIMEDOUT     110
#define E_CONNREFUSED  111
#define E_NOKEY        126
#define E_KEYREVOKED   128

#endif /* AYANA_ERRNO_H */
