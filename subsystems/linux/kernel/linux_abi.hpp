#pragma once

#include <stdint.h>

#include "abi/savanxp_abi.h"

/*
 * The Linux x86-64 ABI as SSLX needs it: numbers, error values and layouts,
 * written here from the documented ABI (arch/x86/entry/syscalls/syscall_64.tbl
 * and include/uapi in the Linux tree). Nothing in this header comes from the
 * POSIX SDK: a Linux value and a SavanXP value with the same name are
 * different things, even when the number is the same.
 */

namespace sslx::abi {

// System call numbers.
constexpr uint64_t kSysRead = 0;
constexpr uint64_t kSysWrite = 1;
constexpr uint64_t kSysOpen = 2;
constexpr uint64_t kSysClose = 3;
constexpr uint64_t kSysStat = 4;
constexpr uint64_t kSysFstat = 5;
constexpr uint64_t kSysLstat = 6;
constexpr uint64_t kSysLseek = 8;
constexpr uint64_t kSysPread64 = 17;
constexpr uint64_t kSysPwrite64 = 18;
// pwritev2 and its one flag SSLX honours: write at the offset given even on
// an O_APPEND descriptor, which musl's pwrite asks for to follow POSIX.
constexpr uint64_t kSysPwritev2 = 328;
constexpr uint64_t kRwfNoAppend = 0x20;
constexpr uint64_t kSysMmap = 9;
constexpr uint64_t kSysMprotect = 10;
constexpr uint64_t kSysMunmap = 11;
constexpr uint64_t kSysBrk = 12;
constexpr uint64_t kSysRtSigaction = 13;
constexpr uint64_t kSysRtSigprocmask = 14;
constexpr uint64_t kSysRtSigreturn = 15;
constexpr uint64_t kSysSigaltstack = 131;
constexpr uint64_t kSysIoctl = 16;
constexpr uint64_t kSysReadv = 19;
constexpr uint64_t kSysWritev = 20;
constexpr uint64_t kSysPipe = 22;
constexpr uint64_t kSysDup = 32;
constexpr uint64_t kSysDup2 = 33;
constexpr uint64_t kSysFork = 57;
constexpr uint64_t kSysVfork = 58;
constexpr uint64_t kSysExecve = 59;
constexpr uint64_t kSysSetpgid = 109;
constexpr uint64_t kSysGetpgrp = 111;
constexpr uint64_t kSysSetsid = 112;
constexpr uint64_t kSysGetpgid = 121;
constexpr uint64_t kSysGetsid = 124;
constexpr uint64_t kTtyGetMode = 0x5401;
constexpr uint64_t kTtySetMode = 0x5402;
constexpr uint64_t kTtySetModeDrain = 0x5403;
constexpr uint64_t kTtySetModeFlush = 0x5404;
constexpr uint64_t kTtySetControlling = 0x540e;
constexpr uint64_t kTtyGetForeground = 0x540f;
constexpr uint64_t kTtySetForeground = 0x5410;
constexpr uint64_t kSysGetppid = 110;
constexpr uint64_t kSysPipe2 = 293;
constexpr uint64_t kSysSelect = 23;
constexpr uint64_t kSysGetpid = 39;
constexpr uint64_t kSysGetgid = 104;
constexpr uint64_t kSysSetuid = 105;
constexpr uint64_t kSysSetgid = 106;
constexpr uint64_t kSysGeteuid = 107;
constexpr uint64_t kSysGetgroups = 115;
constexpr uint64_t kSysSetgroups = 116;
// musl's NGROUPS_MAX: the most supplementary groups initgroups passes.
constexpr uint32_t kMaxGroups = 32;
constexpr uint64_t kSysGetegid = 108;
struct Timeval { int64_t seconds, microseconds; };
constexpr uint64_t kSysMremap = 25;
constexpr uint64_t kSysNanosleep = 35;
constexpr uint64_t kSysGetitimer = 36;
constexpr uint64_t kSysAlarm = 37;
constexpr uint64_t kSysSetitimer = 38;
constexpr uint64_t kSysSendfile = 40;
constexpr uint64_t kSysExit = 60;
constexpr uint64_t kSysWait4 = 61;
constexpr uint64_t kSysKill = 62;
constexpr uint64_t kSysFcntl = 72;
constexpr uint64_t kSysFtruncate = 77;
constexpr uint64_t kSysGetcwd = 79;
constexpr uint64_t kSysChdir = 80;
constexpr uint64_t kSysRename = 82;
constexpr uint64_t kSysMkdir = 83;
constexpr uint64_t kSysUnlink = 87;
constexpr uint64_t kSysReadlink = 89;
constexpr uint64_t kSysSymlink = 88;
constexpr uint64_t kSysUmask = 95;
constexpr uint64_t kSysGetuid = 102;
constexpr uint64_t kSysArchPrctl = 158;
constexpr uint64_t kSysGetdents64 = 217;
constexpr uint64_t kSysSetTidAddress = 218;
constexpr uint64_t kSysClockGettime = 228;
constexpr uint64_t kSysClockGetres = 229;
constexpr uint64_t kSysExitGroup = 231;
constexpr uint64_t kSysGetrandom = 318;

// Local streams and IPv4 transport.
constexpr uint64_t kSysPoll = 7;
constexpr uint64_t kSysAccess = 21;
constexpr uint64_t kSysSocket = 41;
constexpr uint64_t kSysConnect = 42;
constexpr uint64_t kSysSendto = 44;
constexpr uint64_t kSysRecvfrom = 45;
constexpr uint64_t kSysRecvmsg = 47;
constexpr uint64_t kSysShutdown = 48;
constexpr uint64_t kSysBind = 49;
constexpr uint64_t kSysGetsockname = 51;
constexpr uint64_t kSysGetpeername = 52;
constexpr uint64_t kSysSetsockopt = 54;
constexpr uint64_t kSysGetsockopt = 55;
constexpr uint64_t kSysSysinfo = 99;
constexpr uint64_t kSysGetrlimit = 97;
constexpr uint64_t kSysSetrlimit = 160;
constexpr uint64_t kSysPrlimit64 = 302;
constexpr uint64_t kSysGettid = 186;
// ioctl(FIONBIO): set or clear O_NONBLOCK on any descriptor.
constexpr uint32_t kFionbio = 0x5421;
constexpr uint64_t kSysUname = 63;
constexpr uint32_t kOpenNonblock = 04000;
struct Pollfd { int32_t fd; int16_t events; int16_t revents; };
static_assert(sizeof(Pollfd) == 8);
constexpr int16_t kPollIn = 1, kPollOut = 4, kPollErr = 8, kPollHup = 16, kPollNval = 32;
struct Message {
    uint64_t name;
    uint32_t name_length;
    uint32_t pad0;
    uint64_t iov;
    uint64_t iov_count;
    uint64_t control;
    uint64_t control_length;
    int32_t flags;
    uint32_t pad1;
};
static_assert(sizeof(Message) == 56);

// Errors, returned negated in RAX.
constexpr int64_t kEPERM = 1;
constexpr int64_t kESRCH = 3;
constexpr int64_t kENOENT = 2;
constexpr int64_t kEINTR = 4;
constexpr int64_t kEIO = 5;
constexpr int64_t kEAGAIN = 11;
constexpr int64_t kEBADF = 9;
constexpr int64_t kE2BIG = 7;
constexpr int64_t kENOEXEC = 8;
constexpr int64_t kELOOP = 40;
constexpr int64_t kENOMEM = 12;
constexpr int64_t kEACCES = 13;
constexpr int64_t kEFAULT = 14;
constexpr int64_t kENXIO = 6;
constexpr uint64_t kPtyGetNumber = 0x80045430;
constexpr uint64_t kPtySetLock = 0x40045431;
constexpr uint64_t kTtyGetSize = 0x5413;
constexpr uint64_t kTtySetSize = 0x5414;
constexpr int64_t kEEXIST = 17;
constexpr int64_t kENODEV = 19;
constexpr int64_t kENOTDIR = 20;
constexpr int64_t kEISDIR = 21;
constexpr int64_t kEINVAL = 22;
constexpr int64_t kEMFILE = 24;
constexpr int64_t kENOTTY = 25;
constexpr int64_t kESPIPE = 29;
constexpr int64_t kEPIPE = 32;
constexpr int64_t kERANGE = 34;
constexpr int64_t kENAMETOOLONG = 36;
constexpr int64_t kENOSYS = 38;
constexpr int64_t kENOTSOCK = 88;
constexpr int64_t kEDESTADDRREQ = 89;
constexpr int64_t kEMSGSIZE = 90;
constexpr int64_t kENOPROTOOPT = 92;
constexpr int64_t kEPROTONOSUPPORT = 93;
constexpr int64_t kEOPNOTSUPP = 95;
constexpr int64_t kEAFNOSUPPORT = 97;
constexpr int64_t kEADDRINUSE = 98;
constexpr int64_t kEISCONN = 106;
constexpr int64_t kENOTCONN = 107;
constexpr int64_t kECONNREFUSED = 111;
constexpr int64_t kEALREADY = 114;
constexpr int64_t kEINPROGRESS = 115;

// The most one read or write moves (MAX_RW_COUNT): a page short of 2 GiB.
constexpr uint64_t kMaxRwCount = 0x7ffff000;

// mmap and mremap (include/uapi/asm-generic/mman-common.h, mman.h).
constexpr uint64_t kProtRead = 0x1;
constexpr uint64_t kProtWrite = 0x2;
constexpr uint64_t kProtExec = 0x4;
// Accepted and meaningless on x86, as on Linux.
constexpr uint64_t kProtSem = 0x8;
constexpr uint64_t kMapShared = 0x01;
constexpr uint64_t kMapPrivate = 0x02;
constexpr uint64_t kMapSharedValidate = 0x03;
constexpr uint64_t kMapType = 0x0f;
constexpr uint64_t kMapFixed = 0x10;
constexpr uint64_t kMapAnonymous = 0x20;
constexpr uint64_t kMapDenyWrite = 0x0800;
constexpr uint64_t kMapExecutable = 0x1000;
constexpr uint64_t kMapNoReserve = 0x4000;
constexpr uint64_t kMapStack = 0x20000;
constexpr uint64_t kMapFixedNoReplace = 0x100000;
constexpr uint64_t kMremapMayMove = 1;
constexpr uint64_t kMremapFixed = 2;
constexpr uint64_t kMremapDontUnmap = 4;

// open (include/uapi/asm-generic/fcntl.h), lseek.
constexpr uint64_t kOpenAccessMode = 03;
constexpr uint64_t kOpenReadOnly = 00;
constexpr uint64_t kOpenWriteOnly = 01;
constexpr uint64_t kOpenReadWrite = 02;
constexpr uint64_t kOpenCreate = 0100;
constexpr uint64_t kOpenExclusive = 0200;
constexpr uint64_t kOpenNoCtty = 0400;
constexpr uint64_t kOpenTruncate = 01000;
constexpr uint64_t kOpenAppend = 02000;
constexpr uint64_t kOpenLargeFile = 0100000;
constexpr uint64_t kOpenDirectory = 0200000;
constexpr uint64_t kOpenCloseOnExec = 02000000;
constexpr uint64_t kSeekSet = 0;
constexpr uint64_t kSeekCur = 1;
constexpr uint64_t kSeekEnd = 2;

// fcntl commands and descriptor flags (include/uapi/asm-generic/fcntl.h).
constexpr uint64_t kFcntlGetFd = 1;
constexpr uint64_t kFcntlSetFd = 2;
constexpr uint64_t kFcntlGetFl = 3;
constexpr uint64_t kFcntlSetFl = 4;
constexpr uint64_t kFdCloseOnExec = 1;

// struct linux_dirent64 (include/linux/dirent.h): d_name follows d_ino,
// d_off, d_reclen and d_type, and records are 8-byte aligned.
constexpr uint64_t kDirentNameOffset = 19;
constexpr uint8_t kDirentTypeDirectory = 4;
constexpr uint8_t kDirentTypeRegular = 8;
constexpr uint8_t kDirentTypeLink = 10;

// Sockets (include/linux/socket.h, include/linux/net.h,
// include/uapi/asm-generic/socket.h, include/uapi/linux/un.h).
constexpr uint64_t kAfUnix = 1;
constexpr uint64_t kAfInet = 2;
constexpr uint64_t kIpProtoTcp = 6;
constexpr uint64_t kIpProtoUdp = 17;
constexpr uint64_t kSockaddrInSize = 16;
constexpr uint64_t kSockStream = 1;
constexpr uint64_t kSockDgram = 2;
constexpr uint64_t kSockNonblock = 04000;
constexpr uint64_t kSockCloseOnExec = 02000000;
constexpr uint64_t kMsgOob = 0x1;
constexpr uint64_t kMsgTrunc = 0x20;
constexpr uint64_t kMsgDontWait = 0x40;
constexpr uint64_t kMsgNoSignal = 0x4000;
constexpr uint64_t kSolSocket = 1;
constexpr uint64_t kSoType = 3;
constexpr uint64_t kSoError = 4;
constexpr uint64_t kSoSndbuf = 7;
constexpr uint64_t kSolTcp = 6;
constexpr uint64_t kTcpNodelay = 1;
constexpr uint64_t kShutRead = 0;
constexpr uint64_t kShutWrite = 1;
constexpr uint64_t kShutReadWrite = 2;
// sizeof(struct sockaddr_un): the family, then a 108-byte path.
constexpr uint64_t kSockaddrUnSize = 110;
constexpr uint64_t kSockaddrFamilySize = 2;

// struct stat of x86-64 (arch/x86/include/uapi/asm/stat.h).
struct Stat {
    uint64_t dev;
    uint64_t ino;
    uint64_t nlink;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t pad0;
    uint64_t rdev;
    int64_t size;
    int64_t blksize;
    int64_t blocks;
    int64_t atime_sec;
    int64_t atime_nsec;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t ctime_sec;
    int64_t ctime_nsec;
    int64_t unused[3];
};
static_assert(sizeof(Stat) == 144, "x86-64 struct stat is 144 bytes");
constexpr uint32_t kModeSocket = 0140000;
constexpr uint32_t kModeRegular = 0100000;
constexpr uint32_t kModeDirectory = 0040000;
constexpr uint32_t kModeLink = 0120000;
constexpr uint32_t kModeCharacter = 0020000;
constexpr uint32_t kModeFifo = 0010000;

// Clocks and times (include/uapi/linux/time.h).
constexpr uint64_t kClockRealtime = 0;
constexpr uint64_t kClockMonotonic = 1;
// The clock ids Linux has; one past the last.
constexpr uint64_t kClockLimit = 12;
struct Timespec {
    int64_t seconds;
    int64_t nanoseconds;
};
static_assert(sizeof(Timespec) == 16, "struct timespec is two 64-bit words");

// struct sysinfo of x86-64 (include/uapi/linux/sysinfo.h).
struct Sysinfo {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs;
    uint16_t pad;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
};
static_assert(sizeof(Sysinfo) == 112, "x86-64 struct sysinfo is 112 bytes");

// arch_prctl (arch/x86/include/uapi/asm/prctl.h).
constexpr uint64_t kArchSetFs = 0x1002;

// The vectors of readv and writev (UIO_MAXIOV), each a struct iovec.
constexpr uint64_t kIovMax = 1024;
struct Iovec {
    uint64_t base;
    uint64_t length;
};
static_assert(sizeof(Iovec) == 16, "struct iovec is two 64-bit words");

// Every number the subsystem tracks fits below this; the tables in
// syscall_64.tbl stop well before it.
constexpr uint32_t kSyscallLimit = 512;

/* The kernel's error space (sx_status) uses Linux's numbers, so a kernel
 * result passes through unchanged. That matters where the layer does not see
 * the result: a write that blocks on a pipe is finished by whoever wakes the
 * thread, and that code writes the kernel's value into RAX. These asserts are
 * what makes passing it through correct; a kernel error renumbered breaks the
 * build here instead of a Linux program. */
static_assert(SX_EPERM == 1 && SX_ENOENT == 2 && SX_EINTR == 4 && SX_EIO == 5 && SX_E2BIG == 7 &&
              SX_ENOEXEC == 8 && SX_EBADF == 9 && SX_ECHILD == 10 && SX_EAGAIN == 11 &&
              SX_ENOMEM == 12 && SX_EACCES == 13 && SX_EBUSY == 16 && SX_EEXIST == 17 &&
              SX_EXDEV == 18 && SX_ENODEV == 19 && SX_ENOTDIR == 20 && SX_EISDIR == 21 &&
              SX_EINVAL == 22 && SX_ENOTTY == 25 && SX_ENOSPC == 28 && SX_EROFS == 30 &&
              SX_EPIPE == 32 && SX_EDEADLK == 35 && SX_ENAMETOOLONG == 36 && SX_ENOLCK == 37 &&
              SX_ENOSYS == 38 && SX_ENOTEMPTY == 39 &&
              SX_ECONNRESET == 104 && SX_ETIMEDOUT == 110 && SX_ECONNREFUSED == 111,
              "the kernel's error numbers must stay Linux's for SSLX to pass them through");

} // namespace sslx::abi
