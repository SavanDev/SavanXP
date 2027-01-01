#pragma once

/*
 * Neutral wire contract between the kernel and every userland layer.
 *
 * Everything here crosses a boundary: it is data the kernel produces or
 * consumes on behalf of a process, never behaviour. The POSIX surface
 * (syscall numbers, open flags, mode bits, seek, fcntl, poll events,
 * signals, sockets) lives in the SDK's savanxp/syscall.h, which includes
 * this file. A kernel source must never include that one: the kernel
 * speaks this contract and is indifferent to which userland, if any, is
 * built on it.
 *
 * See docs/kernel/KERNEL_NATIVE_API.md for the isolation campaign.
 */

#pragma once

#include <stdint.h>

#define SAVANXP_SDK_VERSION 2
#define SAVANXP_SDK_VERSION_MAJOR 2
#define SAVANXP_SDK_VERSION_MINOR 1

#define SAVANXP_STDIN_FILENO 0
#define SAVANXP_STDOUT_FILENO 1
#define SAVANXP_STDERR_FILENO 2

#define SAVANXP_WAIT_ANY (-1)
#define SAVANXP_MAX_ARGC 15
#define SAVANXP_MAX_ARG_LENGTH 63
#define SAVANXP_PROC_NAME_CAPACITY 32



/*
 * The kernel's own status space (isolation slice E).
 *
 * The kernel returns one of these and nothing else. The values are identical
 * to errno because changing them would change every userland-visible error for
 * no gain, and a migration nobody can observe is not a migration -- the point
 * here is ownership and direction, not arithmetic.
 *
 * The POSIX names below are what the SDK sees. POSIX is downstream: remove the
 * userland and these numbers are still the kernel's, because the kernel no
 * longer names them `savanxp_*` or calls them errno. A userland that wants a
 * different error space maps these in its own translation (docs/
 * KERNEL_NATIVE_API.md, slice E).
 */
enum sx_status {
    SX_EPERM = 1,
    SX_EIO = 5,
    SX_ENOEXEC = 8,
    SX_EACCES = 13,
    SX_EAGAIN = 11,
    SX_EINVAL = 22,
    SX_EBADF = 9,
    SX_ENOENT = 2,
    SX_ENOMEM = 12,
    SX_EBUSY = 16,
    SX_EEXIST = 17,
    SX_ENODEV = 19,
    SX_ENOTDIR = 20,
    SX_EISDIR = 21,
    SX_ENOSPC = 28,
    SX_EPIPE = 32,
    SX_ENOTTY = 25,
    SX_ENOSYS = 38,
    SX_ENOTEMPTY = 39,
    SX_ECHILD = 10,
    SX_E2BIG = 7,
    // A rename across two volumes, and a change on a volume that takes none.
    SX_EXDEV = 18,
    SX_EROFS = 30,
    SX_ECONNRESET = 104,
    SX_ETIMEDOUT = 110,
    SX_ECONNREFUSED = 111,
    // A call cut short because its thread is ending (a kill, or an exec of
    // a sibling). The thread never returns to user mode to see it.
    SX_EINTR = 4,
    // An operation someone turned down before it finished: a shutdown an
    // application cancelled (docs/kernel/POWER.md).
    SX_ECANCELED = 125,
    // A name or a path longer than the VFS, or the volume's format, takes.
    SX_ENAMETOOLONG = 36,
    // File locks (docs/kernel/FILE_LOCKS.md): a wait that would close a
    // cycle of owners waiting on each other, and a full lock table.
    SX_EDEADLK = 35,
    SX_ENOLCK = 37,
    // Large files (docs/kernel/FILESYSTEMS.md, "Capacity"): a size or a write
    // past what the file's volume can store, and a size or position that does
    // not fit the structure an older call returns it in.
    SX_EFBIG = 27,
    SX_EOVERFLOW = 75,
    // Symbolic links (docs/kernel/FILESYSTEMS.md): too many followed in one
    // path, a loop most likely.
    SX_ELOOP = 40,
    // Positioned I/O (docs/kernel/FILESYSTEMS.md): a handle with no
    // position to read or write at, a pipe, socket or device.
    SX_ESPIPE = 29,
};

// El nombre de POSIX para los mismos numeros, para userland. El kernel nunca
// escribe esto.
typedef enum sx_status savanxp_error_code;

#define SAVANXP_EPERM SX_EPERM
#define SAVANXP_EIO SX_EIO
#define SAVANXP_ENOEXEC SX_ENOEXEC
#define SAVANXP_EACCES SX_EACCES
#define SAVANXP_EAGAIN SX_EAGAIN
#define SAVANXP_EINVAL SX_EINVAL
#define SAVANXP_EBADF SX_EBADF
#define SAVANXP_ENOENT SX_ENOENT
#define SAVANXP_ENOMEM SX_ENOMEM
#define SAVANXP_EBUSY SX_EBUSY
#define SAVANXP_EEXIST SX_EEXIST
#define SAVANXP_ENODEV SX_ENODEV
#define SAVANXP_ENOTDIR SX_ENOTDIR
#define SAVANXP_EISDIR SX_EISDIR
#define SAVANXP_ENOSPC SX_ENOSPC
#define SAVANXP_EPIPE SX_EPIPE
#define SAVANXP_ENOTTY SX_ENOTTY
#define SAVANXP_ENOSYS SX_ENOSYS
#define SAVANXP_ENOTEMPTY SX_ENOTEMPTY
#define SAVANXP_ECHILD SX_ECHILD
#define SAVANXP_E2BIG SX_E2BIG
#define SAVANXP_EXDEV SX_EXDEV
#define SAVANXP_EROFS SX_EROFS
#define SAVANXP_ECONNRESET SX_ECONNRESET
#define SAVANXP_ETIMEDOUT SX_ETIMEDOUT
#define SAVANXP_ECONNREFUSED SX_ECONNREFUSED
#define SAVANXP_EINTR SX_EINTR
#define SAVANXP_ECANCELED SX_ECANCELED
#define SAVANXP_ENAMETOOLONG SX_ENAMETOOLONG
#define SAVANXP_EDEADLK SX_EDEADLK
#define SAVANXP_ENOLCK SX_ENOLCK
#define SAVANXP_EFBIG SX_EFBIG
#define SAVANXP_ESPIPE SX_ESPIPE
#define SAVANXP_EOVERFLOW SX_EOVERFLOW
#define SAVANXP_ELOOP SX_ELOOP


struct savanxp_stat {
    uint32_t st_mode;
    uint32_t st_size;
};

/* SAVANXP_SYS_STAT_EX / FSTAT_EX: what STAT says, plus ownership and the
 * modification time. STAT and FSTAT keep the 8-byte struct above, because
 * binaries built before ownership pass a buffer that size. */
struct savanxp_stat_ex {
    uint32_t st_mode;
    uint32_t st_size;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_mtime; /* seconds since 1970 UTC; 0 if unknown */
    uint32_t st_nlink;
    uint32_t node_number; /* Identical for all names and handles of a live vnode. */
};

/* SAVANXP_SYS_STAT64 / FSTAT64: STAT_EX with a 64-bit size. STAT and STAT_EX
 * keep their 32-bit size and fail with -EOVERFLOW for a file past 4 GiB - 1
 * rather than report a truncated one. */
struct savanxp_stat64 {
    uint32_t st_mode;
    uint32_t st_uid;
    uint64_t st_size;
    uint32_t st_gid;
    uint32_t st_nlink;
    uint64_t st_mtime; /* seconds since 1970 UTC; 0 if unknown */
    uint32_t node_number; /* Identical for all names and handles of a live vnode. */
    uint32_t reserved;
};

/* SAVANXP_SYS_GET_IDENTITY. uid is who the person is, euid whom the process
 * acts as; they differ in an elevated process. */
struct savanxp_identity {
    uint32_t uid;
    uint32_t euid;
    uint32_t gid;
    uint32_t reserved;
};



/* El proceso ocioso. Existe siempre, corre cuando no hay nada listo y es el
 * que vuelve calculable el uso de CPU del sistema: lo que el idle NO se llevo
 * es lo que se llevaron los demas. */
#define SAVANXP_PROC_FLAG_IDLE (1u << 0)
/* It acts as the system (euid 0): a service, or a program elevated through
 * the broker (docs/kernel/USERS_AND_PERMISSIONS.md). */
#define SAVANXP_PROC_FLAG_SYSTEM (1u << 1)

struct savanxp_process_info {
    uint32_t pid;
    uint32_t parent_pid;
    int32_t exit_code;
    uint32_t state;
    char name[32];

    /* Live counters. `cpu_ticks` are timer ticks consumed by this process
     * since it started: read it as a difference against
     * savanxp_system_info.cpu_ticks_total, never on its own. `memory_bytes`
     * are the user pages mapped at this instant. */
    uint64_t cpu_ticks;
    uint64_t memory_bytes;
    uint32_t handle_count;
    uint32_t flags;          /* SAVANXP_PROC_FLAG_* */

    /* ---- v2: everything below is new, and only callers that pass a size
     * (SXN_SYS_PROCESS_SNAPSHOT) receive it. POSIX's PROC_INFO still writes
     * SAVANXP_PROCESS_INFO_V1_SIZE bytes, the struct binaries built before
     * pass. ---- */

    /* The part of cpu_ticks whose tick found the process in ring 0: inside a
     * system call or an interrupt it was charged for. Same rule, same
     * denominator. */
    uint64_t kernel_ticks;
    uint32_t thread_count;   /* live threads; 0 for an ended process */
    uint32_t uid;            /* real uid (docs/kernel/USERS_AND_PERMISSIONS.md) */
};

/* The size of savanxp_process_info before kernel_ticks was appended. */
#define SAVANXP_PROCESS_INFO_V1_SIZE 72u



struct savanxp_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};


enum savanxp_event_flags {
    SAVANXP_EVENT_AUTO_RESET = 0,
    SAVANXP_EVENT_MANUAL_RESET = 1u << 0,
    SAVANXP_EVENT_INITIAL_SET = 1u << 1,
};

enum savanxp_dir_watch_flags {
    SAVANXP_DIR_WATCH_FILE_NAME = 1u << 0,
    SAVANXP_DIR_WATCH_DIR_NAME = 1u << 1,
    SAVANXP_DIR_WATCH_WRITE = 1u << 2,
    SAVANXP_DIR_WATCH_SIZE = 1u << 3,
    SAVANXP_DIR_WATCH_ATTRIB = 1u << 4,
    SAVANXP_DIR_WATCH_ALL = 0x1fu,
    SAVANXP_DIR_WATCH_SUBTREE = 1u << 0,
};

enum savanxp_wait_flags {
    SAVANXP_WAIT_FLAG_ANY = 0,
    SAVANXP_WAIT_FLAG_ALL = 1u << 0,
};

enum savanxp_timer_flags {
    SAVANXP_TIMER_AUTO_RESET = 0,
    SAVANXP_TIMER_MANUAL_RESET = 1u << 0,
};

enum savanxp_section_flags {
    SAVANXP_SECTION_READ = 1u << 0,
    SAVANXP_SECTION_WRITE = 1u << 1,
    /* Pide que las paginas de la vista se puedan ejecutar. Sin este bit salen
     * con NX, como antes. Combinado con WRITE se rechaza: el kernel no hace
     * jamas una vista que sea escribible y ejecutable a la vez. */
    SAVANXP_SECTION_EXEC = 1u << 2,
};

enum savanxp_view_flags {
    SAVANXP_VIEW_PRIVATE = 1u << 8,
};

enum savanxp_timer_backend {
    SAVANXP_TIMER_NONE = 0,
    SAVANXP_TIMER_LOCAL_APIC = 1,
    SAVANXP_TIMER_PIT = 2,
};

/* The SxFS volume's consistency report, the in-system equivalent of what
 * `sxfs-cli check` does on the host. It is READ-ONLY: it repairs nothing and
 * cannot make an already broken volume worse, so it can run with the root
 * volume mounted. Returns 0 if the report was filled, or a negative error.
 *
 * Every `*_blocks` and `*_inodes` counter is zero on a healthy volume. The ones
 * that are not describe the defect:
 *
 *   leaked_blocks       sector taken in the bitmap that no inode claims
 *   lost_blocks         sector claimed by an inode and free in the bitmap
 *   double_claimed      two inodes on the same sector
 *   metadata_unmarked   sector in [0, data_lba) the bitmap considers free
 *   orphan_inodes       allocated inode no directory reaches
 *   alias_inodes        two directory entries point at the same inode
 *   duplicate_names     a name repeated within one directory
 *   bad_dir_entries     a directory entry that does not validate
 *   unreadable_dirs     a directory that cannot be read, or deeper than the limit
 *   unowned_inodes      with ownership recorded, an inode with mode 0 or a mode
 *                       whose type bits disagree with its type
 *
 * A non-zero `journal_pending` means a transaction was left half done; the
 * mount has retried it, so this reports a finding.
 */
struct savanxp_fscheck_report {
    uint32_t total_sectors;
    uint32_t data_lba;
    uint32_t sequence;
    uint32_t journal_pending;
    uint8_t clean_shutdown;
    uint8_t journal_valid;
    uint8_t ownership_recorded;
    /* Deletions committed and not finished (docs/fs/SXFS_NAMESPACE.md): files
     * unlinked while open. Not a finding. Saturates at 255. */
    uint8_t pending_deletions;
    uint32_t inodes_allocated;
    uint32_t files;
    uint32_t directories;
    uint32_t data_sectors;
    uint32_t data_used_sectors;
    uint32_t data_claimed_sectors;
    uint32_t leaked_blocks;
    uint32_t lost_blocks;
    uint32_t double_claimed;
    uint32_t metadata_unmarked;
    uint32_t orphan_inodes;
    uint32_t alias_inodes;
    uint32_t duplicate_names;
    uint32_t bad_dir_entries;
    uint32_t unreadable_dirs;

    /* Metadata cost since boot. A commit writes the metadata sectors it
     * changed twice (journal and home), so `metadata_bytes_written` grows with
     * how much each transaction touches. See docs/fs/SXFS_JOURNAL.md. */
    uint32_t metadata_commits;
    /* With ownership recorded: reachable inodes whose mode is 0 or disagrees
     * with their type. A finding. */
    uint32_t unowned_inodes;
    uint64_t metadata_bytes_written;
};

struct savanxp_system_info {
    char bootloader_name[32];
    char bootloader_version[32];
    char firmware[16];
    uint8_t input_ready;
    uint8_t framebuffer_ready;
    uint8_t net_present;
    uint8_t speaker_ready;
    uint8_t block_ready;
    uint8_t sxfs_mounted;
    uint16_t reserved0;
    uint32_t timer_backend;
    uint32_t timer_frequency_hz;
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint32_t framebuffer_bpp;
    uint32_t pci_device_count;
    uint32_t sxfs_file_count;
    /* Secciones vivas en la tabla global, y cuantas de ellas estan respaldadas
     * por un archivo. Las respaldadas se comparten entre procesos por inode, asi
     * que dos procesos con la misma libreria deberian sumar 1 entre los dos. */
    uint32_t sections_live;
    uint32_t file_sections_live;
    /* Motivo del ultimo fallo de map_view/map_view_at. */
    uint32_t last_view_failure;
    uint64_t memory_usable_bytes;
    uint64_t memory_reclaimable_bytes;
    uint64_t memory_total_pages;
    uint64_t sxfs_total_bytes;
    uint64_t sxfs_used_bytes;
    uint64_t sxfs_free_bytes;
    uint64_t initramfs_size;
    uint64_t uptime_ms;

    /* ---- estado vivo y identidad del procesador --------------------------
     *
     * Todo lo de arriba se responde con lo que el boot dejo anotado. Esto se
     * mide en el momento de preguntar, y es lo que hace posible un
     * administrador de tareas: la memoria que queda libre AHORA y el contador
     * de ticks contra el que se comparan los `cpu_ticks` de cada proceso.
     *
     * `cpu_ticks_total` y `savanxp_process_info.cpu_ticks` solo significan algo
     * juntos y del MISMO par de muestras: el uso de CPU es el cociente entre
     * los dos incrementos, no un valor que se pueda leer de una sola lectura.
     */
    uint64_t memory_free_bytes;
    uint64_t cpu_ticks_total;
    uint32_t process_count;
    uint32_t cpu_count;      /* cores que reporto el bootloader */
    uint32_t cpu_online;     /* cores que corren procesos (uno ocioso por cada uno) */
    uint32_t cpu_khz;        /* reloj del procesador; 0 si no se calibro */
    uint32_t cpu_features;   /* enum savanxp_cpu_feature */

    /* Hardware de red que EXISTE en el bus, que no es lo mismo que
     * `net_present`: ese dice que un driver reclamo el adaptador, y este que
     * hay un dispositivo PCI de clase red enchufado. Los dos juntos son los que
     * distinguen "esta maquina no tiene placa de red" de "tiene una que este
     * sistema todavia no sabe manejar", que es lo que pasa en VirtualBox, donde
     * la placa por default es una Intel PRO/1000. Decirle "sin adaptador" a la
     * segunda es mentir sobre la maquina. */
    uint8_t net_hardware;
    uint8_t reserved1;
    uint16_t net_hardware_vendor;
    uint16_t net_hardware_device;
    uint16_t reserved2;
    char cpu_vendor[16];     /* "GenuineIntel", "AuthenticAMD", ... */
    char cpu_brand[52];      /* marca declarada por el CPU; vacio si no la da */
};

enum savanxp_cpu_feature {
    SAVANXP_CPU_FEATURE_SSE2 = 1u << 0,
    SAVANXP_CPU_FEATURE_PAE = 1u << 1,
    SAVANXP_CPU_FEATURE_NX = 1u << 2,
    SAVANXP_CPU_FEATURE_LONG_MODE = 1u << 3,
    SAVANXP_CPU_FEATURE_X2APIC = 1u << 4,
    SAVANXP_CPU_FEATURE_HYPERVISOR = 1u << 5,
};

/* SAVANXP_SYS_RANDOM_STATUS: the kernel generator's state, the same layout
 * as SUN's struct sxn_random_status (docs/kernel/RANDOM.md). */
struct savanxp_random_status {
    uint32_t seeded;
    uint32_t sources;   /* SAVANXP_RANDOM_SOURCE_* bits */
    uint32_t pool_bits;
    uint32_t reseeds;
};
#define SAVANXP_RANDOM_SOURCE_VIRTIO_RNG (1u << 0)
#define SAVANXP_RANDOM_SOURCE_RDSEED (1u << 1)
#define SAVANXP_RANDOM_SOURCE_RDRAND (1u << 2)
#define SAVANXP_RANDOM_SOURCE_TIMING (1u << 3)

/* SAVANXP_SYS_CLOCK_STATUS: whether the date can be believed, the same
 * layout as SUN's struct sxn_clock_status (docs/kernel/TIME.md). */
struct savanxp_clock_status {
    uint32_t valid;
    uint32_t source; /* SAVANXP_CLOCK_SOURCE_* */
    uint32_t reason; /* SAVANXP_CLOCK_* */
    uint32_t reserved;
    uint64_t now;
    uint64_t floor;
};
#define SAVANXP_CLOCK_SOURCE_NONE 0u
#define SAVANXP_CLOCK_SOURCE_RTC 1u
#define SAVANXP_CLOCK_SOURCE_SET 2u
#define SAVANXP_CLOCK_OK 0u
#define SAVANXP_CLOCK_NO_DATE 1u
#define SAVANXP_CLOCK_BEFORE_FLOOR 2u
#define SAVANXP_CLOCK_AFTER_CEILING 3u

/* SAVANXP_SYS_TIMEZONE_GET / SAVANXP_SYS_TIMEZONE_SET: system POSIX TZ
 * string and hardware RTC mode (docs/roadmaps/open/TIMEZONE_ROADMAP.md).
 * Same layout as SUN's struct sxn_timezone. */
#define SAVANXP_TZ_CAPACITY 64u
#define SAVANXP_RTC_MODE_UTC 0u
#define SAVANXP_RTC_MODE_LOCAL 1u
struct savanxp_timezone {
    char tz[SAVANXP_TZ_CAPACITY];
    uint32_t rtc_mode;  /* SAVANXP_RTC_MODE_UTC or SAVANXP_RTC_MODE_LOCAL */
    int32_t offset_sec; /* Current offset east of UTC in seconds (ignored on set). */
};

/* SAVANXP_SYS_STORAGE_SNAPSHOT: one storage device (a disk, a partition, the
 * LiveCD's memory volume), what is on it and where it is mounted. The same
 * layout as SUN's struct sxn_storage_device; grows at the end only
 * (docs/userland/DISK_MANAGEMENT.md). */
#define SAVANXP_STORAGE_NAME_CAPACITY 24u
#define SAVANXP_STORAGE_MOUNT_CAPACITY 32u
struct savanxp_storage_device {
    uint32_t id;               /* stable for the device's life; never reused */
    uint32_t generation;       /* bumps whenever any device or mount changes */
    uint32_t kind;             /* SAVANXP_STORAGE_DISK and the rest */
    uint32_t flags;            /* SAVANXP_STORAGE_WRITABLE and the rest */
    uint32_t parent_id;        /* partitions: the disk's id; 0 otherwise */
    uint32_t scheme;           /* SAVANXP_STORAGE_SCHEME_* */
    uint32_t partition_number; /* 1-based table entry; 0 for a disk */
    uint32_t mbr_type;         /* MBR partitions only */
    uint64_t sector_count;     /* 512-byte sectors, as reachable */
    uint64_t start_lba;        /* partitions: offset in the parent */
    uint64_t device_sectors;   /* the size the device reports */
    uint8_t type_guid[16];     /* GPT partitions: as stored on disk */
    uint8_t unique_guid[16];   /* GPT partitions; GPT disks: the disk GUID */
    char name[SAVANXP_STORAGE_NAME_CAPACITY]; /* "ahci1", "ahci1p2" */
    char model[48];
    char serial[24];
    char label[40];            /* the GPT partition name, ASCII */
    char fs_name[16];          /* "sxfs", "sxfs3", "fat" or "" when unknown */
    char mount_point[SAVANXP_STORAGE_MOUNT_CAPACITY]; /* "" when not mounted */
    uint64_t total_bytes;      /* mounted volumes only */
    uint64_t used_bytes;
    uint64_t free_bytes;
    uint32_t file_count;
    uint32_t reserved;
};
#define SAVANXP_STORAGE_DEVICE_V1_SIZE ((uint32_t)sizeof(struct savanxp_storage_device))
#define SAVANXP_STORAGE_DISK 1u
#define SAVANXP_STORAGE_PARTITION 2u
#define SAVANXP_STORAGE_MEMORY 3u
#define SAVANXP_STORAGE_WRITABLE (1u << 0)
#define SAVANXP_STORAGE_MOUNTED (1u << 1)
#define SAVANXP_STORAGE_CHILD_MOUNTED (1u << 2)
#define SAVANXP_STORAGE_SYSTEM (1u << 3)
#define SAVANXP_STORAGE_ESP (1u << 4)
#define SAVANXP_STORAGE_TRUNCATED (1u << 5)
#define SAVANXP_STORAGE_GPT_BACKUP (1u << 6)
#define SAVANXP_STORAGE_READ_ONLY (1u << 7)
#define SAVANXP_STORAGE_SCHEME_NONE 0u
#define SAVANXP_STORAGE_SCHEME_MBR 1u
#define SAVANXP_STORAGE_SCHEME_GPT 2u
#define SAVANXP_STORAGE_SCHEME_DAMAGED 3u

/* SAVANXP_SYS_DEVICE_SNAPSHOT: one hardware instance of the inventory. The
 * same layout and values as SUN's struct sxn_device_info; grows at the end
 * only (docs/kernel/DEVICE_INVENTORY.md). */
#define SAVANXP_DEVICE_BUS_ROOT 1u
#define SAVANXP_DEVICE_BUS_PCI 2u
#define SAVANXP_DEVICE_BUS_PLATFORM 3u
#define SAVANXP_DEVICE_BUS_USB 4u
#define SAVANXP_DEVICE_BUS_USB_INTERFACE 5u
#define SAVANXP_DEVICE_CLASS_UNKNOWN 0u
#define SAVANXP_DEVICE_CLASS_COMPUTER 1u
#define SAVANXP_DEVICE_CLASS_SYSTEM 2u
#define SAVANXP_DEVICE_CLASS_DISPLAY 3u
#define SAVANXP_DEVICE_CLASS_SOUND 4u
#define SAVANXP_DEVICE_CLASS_NETWORK 5u
#define SAVANXP_DEVICE_CLASS_KEYBOARD 6u
#define SAVANXP_DEVICE_CLASS_POINTER 7u
#define SAVANXP_DEVICE_CLASS_INPUT 8u
#define SAVANXP_DEVICE_CLASS_STORAGE 9u
#define SAVANXP_DEVICE_CLASS_DISK 10u
#define SAVANXP_DEVICE_CLASS_USB 11u
#define SAVANXP_DEVICE_CLASS_USB_DEVICE 12u
#define SAVANXP_DEVICE_DISCOVERED 1u
#define SAVANXP_DEVICE_UNBOUND 2u
#define SAVANXP_DEVICE_STARTING 3u
#define SAVANXP_DEVICE_STARTED 4u
#define SAVANXP_DEVICE_QUIESCING 5u
#define SAVANXP_DEVICE_DISABLED 6u
#define SAVANXP_DEVICE_FAILED 7u
#define SAVANXP_DEVICE_REMOVED 8u
#define SAVANXP_DEVICE_REASON_NONE 0u
#define SAVANXP_DEVICE_REASON_NOT_CLAIMED 1u
#define SAVANXP_DEVICE_REASON_START_FAILED 2u
#define SAVANXP_DEVICE_REASON_BOOT_OPTION 3u
#define SAVANXP_DEVICE_REASON_UNSUPPORTED 4u
#define SAVANXP_DEVICE_SYNTHETIC (1u << 0)
#define SAVANXP_DEVICE_FIRMWARE (1u << 1)
#define SAVANXP_DEVICE_REMOVABLE (1u << 2)
#define SAVANXP_DEVICE_RESOURCE_MEMORY 1u
#define SAVANXP_DEVICE_RESOURCE_IO_PORT 2u
#define SAVANXP_DEVICE_RESOURCE_IRQ 3u
#define SAVANXP_DEVICE_RESOURCE_64BIT (1u << 0)
#define SAVANXP_DEVICE_RESOURCE_PREFETCHABLE (1u << 1)
#define SAVANXP_DEVICE_RESOURCE_CLAIMED (1u << 2)
#define SAVANXP_DEVICE_RESOURCE_SHARED (1u << 3)
#define SAVANXP_DEVICE_MAX_RESOURCES 8u
struct savanxp_device_resource {
    uint32_t kind;
    uint32_t flags;
    uint64_t start;
    uint64_t length;           /* 0 = not recorded */
};
struct savanxp_device_info {
    uint32_t id;               /* stable for the instance's life; never reused */
    uint32_t parent_id;        /* 0 for the computer */
    uint32_t generation;       /* the same in every record of one snapshot */
    uint32_t bus;              /* SAVANXP_DEVICE_BUS_* */
    uint32_t device_class;     /* SAVANXP_DEVICE_CLASS_* */
    uint32_t state;            /* SAVANXP_DEVICE_STARTED and the rest */
    uint32_t reason;           /* SAVANXP_DEVICE_REASON_* */
    uint32_t flags;            /* SAVANXP_DEVICE_SYNTHETIC and the rest */
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t subsystem_vendor_id;
    uint16_t subsystem_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t protocol;
    uint8_t revision;
    uint8_t bus_number;
    uint8_t device_number;
    uint8_t function_number;
    uint8_t usb_speed;
    uint16_t usb_version;
    uint16_t device_version;
    uint32_t resource_count;
    char name[48];
    char manufacturer[32];
    char driver[16];
    char location[32];
    struct savanxp_device_resource resources[SAVANXP_DEVICE_MAX_RESOURCES];
    /* Since v2: who is using it while started (open handles, class
     * sessions, queued requests, callbacks); a stop is refused while any
     * is not 0. PCI functions only; 0 elsewhere. */
    uint32_t handles;
    uint32_t sessions;
    uint32_t requests;
    uint32_t callbacks;
};
/* Before the holders; a caller built against it gets each record up to there. */
#define SAVANXP_DEVICE_INFO_V1_SIZE 376u
#define SAVANXP_DEVICE_INFO_V2_SIZE ((uint32_t)sizeof(struct savanxp_device_info))

struct savanxp_realtime {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t valid;
};

#define SAVANXP_IOCTL(group, number) ((((group) & 0xffffu) << 16) | ((number) & 0xffffu))

enum savanxp_ioctl_group {
    SAVANXP_IOCTL_GROUP_FB = 0x1001,
    SAVANXP_IOCTL_GROUP_NET = 0x1002,
    SAVANXP_IOCTL_GROUP_PCSPK = 0x1003,
    SAVANXP_IOCTL_GROUP_GPU = 0x1004,
    SAVANXP_IOCTL_GROUP_AUDIO = 0x1005,
    SAVANXP_IOCTL_GROUP_POWER = 0x1006,
    SAVANXP_IOCTL_GROUP_CLIPBOARD = 0x1007,
    SAVANXP_IOCTL_GROUP_INPUT = 0x1008,
    SAVANXP_IOCTL_GROUP_PTY = 0x1009,
};

/* PTY allocation/size via the same device-control entry point on SUN and
 * POSIX. GET_NUMBER writes a uint32_t; SET_LOCK reads an int32_t (0 unlocks).
 * GET_SIZE and SET_SIZE transfer this eight-byte record on either endpoint. */
enum savanxp_pty_ioctl {
    PTY_IOC_GET_NUMBER = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 1),
    PTY_IOC_SET_LOCK = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 2),
    PTY_IOC_GET_SIZE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 3),
    PTY_IOC_SET_SIZE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 4),
    PTY_IOC_GET_MODE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 5),
    PTY_IOC_SET_MODE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 6),
    PTY_IOC_SET_MODE_DRAIN = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 7),
    PTY_IOC_SET_MODE_FLUSH = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PTY, 8),
};
/* Core tty mode flags; the Linux bridge uses the matching termios layout.
 * The local PTY has no hardware baud/flow control. */
struct savanxp_pty_mode {
    uint32_t input, output, control, local;
    uint8_t line, chars[19];
};
struct savanxp_pty_size {
    uint16_t rows, columns, xpixel, ypixel;
};

/* The layouts the keyboard core applies (docs/kernel/INPUT.md). ES_LA is
 * Latin American Spanish, ES Spanish as in Spain; EN, US English, is the
 * default. The values are what keyboard.cfg stores, so they never change;
 * a new layout takes the next one, and COUNT follows it. */
enum savanxp_keyboard_layout {
    SAVANXP_KEYBOARD_LAYOUT_ES_LA = 0,
    SAVANXP_KEYBOARD_LAYOUT_EN = 1,
    SAVANXP_KEYBOARD_LAYOUT_ES = 2,
    SAVANXP_KEYBOARD_LAYOUT_COUNT = 3,
};

/* Pointer speed, the Mouse Properties slider: 1 (slowest) to 20 (fastest),
 * 10 moves the pointer one to one. The kernel scales the deltas of relative
 * pointers (PS/2, USB mice) for every reader; an absolute pointer (a tablet)
 * reports a position and is not scaled (docs/kernel/INPUT.md#pointer-speed). */
#define SAVANXP_POINTER_SPEED_MIN 1
#define SAVANXP_POINTER_SPEED_DEFAULT 10
#define SAVANXP_POINTER_SPEED_MAX 20

/* SET_LAYOUT manda el valor de savanxp_keyboard_layout directo como argument
 * (no como puntero: es un escalar de un bit de informacion). GET_LAYOUT
 * devuelve el layout activo como el propio valor de retorno no-negativo del
 * ioctl, mismo convenio que usan los fds (negativo = -errno). */
enum savanxp_input_ioctl {
    INPUT_IOC_SET_LAYOUT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_INPUT, 1),
    INPUT_IOC_GET_LAYOUT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_INPUT, 2),
    /* On /dev/input0 or /dev/mouse0: the caller becomes the device's only
     * reader until it exits, and a read by anybody else is -EBUSY. Only the
     * system may claim (-EPERM), and only an unclaimed device (-EBUSY).
     * windowd claims both, so the answer to the elevation prompt can only
     * come from what it reads (docs/kernel/USERS_AND_PERMISSIONS.md). A
     * device nobody claimed reads as before. */
    INPUT_IOC_CLAIM = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_INPUT, 3),
    /* On /dev/pointer (0666, no events) or /dev/mouse0. SET takes the speed
     * (SAVANXP_POINTER_SPEED_MIN..MAX) as the argument itself and needs write
     * access; out of range is -EINVAL. GET returns it as the non-negative
     * result. */
    INPUT_IOC_SET_POINTER_SPEED = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_INPUT, 4),
    INPUT_IOC_GET_POINTER_SPEED = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_INPUT, 5),
};

enum savanxp_net_ioctl {
    NET_IOC_GET_INFO = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_NET, 1),
    NET_IOC_UP = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_NET, 2),
    NET_IOC_PING = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_NET, 3),
    NET_IOC_GET_TCP_STATS = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_NET, 4),
    NET_IOC_SET_TCP_FAULT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_NET, 5),
    NET_IOC_GET_TCP_LIFETIMES = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_NET, 6),
    NET_IOC_GET_DNS = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_NET, 7),
};

enum savanxp_net_status {
    SAVANXP_NET_STATUS_UNKNOWN = 0,
    SAVANXP_NET_STATUS_IDLE = 1,
    SAVANXP_NET_STATUS_READY = 2,
    SAVANXP_NET_STATUS_NO_DEVICE = 3,
    SAVANXP_NET_STATUS_BRING_UP_FAILED = 4,
    SAVANXP_NET_STATUS_TX_FAILED = 5,
    SAVANXP_NET_STATUS_TX_TIMEOUT = 6,
    SAVANXP_NET_STATUS_RX_INVALID = 7,
    SAVANXP_NET_STATUS_ARP_RESOLVING = 8,
    SAVANXP_NET_STATUS_ARP_RESOLVED = 9,
    SAVANXP_NET_STATUS_ARP_TIMEOUT = 10,
    SAVANXP_NET_STATUS_ICMP_SENT = 11,
    SAVANXP_NET_STATUS_ICMP_REPLY = 12,
    SAVANXP_NET_STATUS_ICMP_TIMEOUT = 13,
    SAVANXP_NET_STATUS_TCP_SYN_SENT = 14,
    SAVANXP_NET_STATUS_TCP_ESTABLISHED = 15,
    SAVANXP_NET_STATUS_TCP_FIN = 16,
    SAVANXP_NET_STATUS_TCP_TIMEOUT = 17,
    SAVANXP_NET_STATUS_TCP_RESET = 18,
};

enum savanxp_pcspk_ioctl {
    PCSPK_IOC_BEEP = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PCSPK, 1),
    PCSPK_IOC_STOP = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_PCSPK, 2),
};

enum savanxp_gpu_ioctl {
    GPU_IOC_GET_INFO = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 1),
    GPU_IOC_ACQUIRE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 2),
    GPU_IOC_RELEASE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 3),
    GPU_IOC_PRESENT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 4),
    GPU_IOC_PRESENT_REGION = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 5),
    GPU_IOC_SET_MODE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 6),
    GPU_IOC_IMPORT_SECTION = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 7),
    GPU_IOC_RELEASE_SURFACE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 8),
    GPU_IOC_PRESENT_SURFACE_REGION = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 9),
    GPU_IOC_WAIT_IDLE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 10),
    GPU_IOC_GET_STATS = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 11),
    GPU_IOC_GET_SCANOUTS = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 12),
    GPU_IOC_REFRESH_SCANOUTS = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 13),
    GPU_IOC_SET_CURSOR = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 14),
    GPU_IOC_MOVE_CURSOR = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 15),
    GPU_IOC_GET_PRESENT_TIMELINE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 16),
    GPU_IOC_WAIT_PRESENT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 17),
    GPU_IOC_GET_CONNECTOR_PROPERTIES = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 18),
    GPU_IOC_CREATE_PRESENT_EVENT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 19),
    GPU_IOC_CREATE_SCANOUT_EVENT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 20),
    GPU_IOC_PRESENT_SURFACE_BATCH = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 21),
    /* 3D (virgl). Any process may call these: they are not part of the
     * display session. docs/roadmaps/open/VIRGL_ROADMAP.md. */
    GPU_IOC_3D_GET_CAPSET = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 22),
    GPU_IOC_3D_CREATE_CONTEXT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 23),
    GPU_IOC_3D_DESTROY_CONTEXT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 24),
    GPU_IOC_3D_CREATE_RESOURCE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 25),
    GPU_IOC_3D_DESTROY_RESOURCE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 26),
    GPU_IOC_3D_SUBMIT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 27),
    GPU_IOC_3D_TRANSFER = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_GPU, 28),
};

enum savanxp_audio_ioctl {
    AUDIO_IOC_GET_INFO = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 1),
    /* Volumen maestro de reproduccion, 0..100. SET lleva el valor directo
     * como argument (no como puntero: es un escalar, igual que
     * INPUT_IOC_SET_LAYOUT) y exige acceso de escritura; GET lo devuelve
     * como el propio valor de retorno no-negativo del ioctl. Se aplica en
     * el kernel a todo lo que llegue a /dev/audio0, escriba quien escriba,
     * asi que un control en la barra y un juego hablan del mismo numero.
     * 100 es identidad: el periodo viaja sin tocarse. */
    AUDIO_IOC_SET_VOLUME = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 2),
    AUDIO_IOC_GET_VOLUME = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 3),
    /* Silencio maestro, 0 (suena) o 1 (mudo). Mismo convenio escalar que el
     * volumen. Mudo equivale a ganancia cero pero conserva el volumen para
     * al quitarlo volver al nivel anterior. */
    AUDIO_IOC_SET_MUTED = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 4),
    AUDIO_IOC_GET_MUTED = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 5),
    /* GET takes savanxp_audio_endpoint_query; ENOENT ends enumeration.
     * SELECT takes savanxp_audio_endpoint_selection and requires write access
     * plus ownership of the affected PCM direction, or an idle direction. */
    AUDIO_IOC_GET_ENDPOINT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 6),
    AUDIO_IOC_SELECT_ENDPOINT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 7),
    AUDIO_IOC_CAPTURE_GET_INFO = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 8),
    AUDIO_IOC_CAPTURE_START = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 9),
    AUDIO_IOC_CAPTURE_READ = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 10),
    AUDIO_IOC_CAPTURE_STOP = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 11),
    AUDIO_IOC_CAPTURE_GET_STATE = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 12),
    AUDIO_IOC_CAPTURE_SET_VOLUME = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 13),
    AUDIO_IOC_CAPTURE_SET_MUTED = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_AUDIO, 14),
};

/*
 * Asking for a shutdown (docs/kernel/POWER.md#ending-the-session). init owns
 * it: a program connects to init's port, writes one request and reads up to
 * two replies. The first (stage ACCEPTED) comes at once: status 0, or -EBUSY
 * while another shutdown is under way. The second (stage DONE) comes once
 * the session has ended: status 0 when the machine is about to power off or
 * restart, -ECANCELED when an application turned its close down and nothing
 * happened. A requester that only wants to start it closes after the first.
 * Any process may ask, as any process may open /dev/power today.
 *
 * init asks the session manager the same way, on its own port, which serves
 * only its parent: one request (action END_SESSION), one DONE reply.
 */
#define SAVANXP_SHUTDOWN_PORT_NAME "shutdown"
#define SAVANXP_SESSION_PORT_NAME "sessiond"
#define SAVANXP_SHUTDOWN_MAGIC 0x4e574453u /* "SDWN" */

enum savanxp_shutdown_action {
    SAVANXP_SHUTDOWN_POWER_OFF = 1,
    SAVANXP_SHUTDOWN_REBOOT = 2,
    SAVANXP_SHUTDOWN_END_SESSION = 3, /* init -> sessiond only */
};

enum savanxp_shutdown_stage {
    SAVANXP_SHUTDOWN_STAGE_ACCEPTED = 1,
    SAVANXP_SHUTDOWN_STAGE_DONE = 2,
};

struct savanxp_shutdown_request {
    uint32_t magic;  /* SAVANXP_SHUTDOWN_MAGIC */
    uint32_t action; /* enum savanxp_shutdown_action */
    uint32_t reserved[2];
};

struct savanxp_shutdown_reply {
    int32_t status;  /* 0 or -errno */
    uint32_t stage;  /* enum savanxp_shutdown_stage */
    uint32_t reserved[2];
};

/* The control channel of a service init starts, as Windows' service control
 * manager has one to each service (docs/kernel/POWER.md#services). init
 * starts the service with SAVANXP_SERVICE_ARGUMENT and the read end of a pipe
 * as its standard input, SAVANXP_SERVICE_CONTROL_HANDLE; a record on it is a
 * request, and end of file means init is gone. A service started any other
 * way reads nothing from it. */
#define SAVANXP_SERVICE_ARGUMENT "--service"
#define SAVANXP_SERVICE_CONTROL_HANDLE 0
#define SAVANXP_SERVICE_CONTROL_MAGIC 0x43565353u /* "SSVC" */

enum savanxp_service_control_code {
    /* The machine is going down: make durable what has to be, then exit.
     * init waits a few seconds before it ends the service anyway. */
    SAVANXP_SERVICE_CONTROL_SHUTDOWN = 1,
};

struct savanxp_service_control {
    uint32_t magic;    /* SAVANXP_SERVICE_CONTROL_MAGIC */
    uint32_t control;  /* enum savanxp_service_control_code */
    uint32_t reserved[2];
};

enum savanxp_power_ioctl {
    POWER_IOC_SHUTDOWN = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_POWER, 1),
    POWER_IOC_REBOOT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_POWER, 2),
    /* Stops the kernel on purpose: the writeback queue is synced, then
     * panic(). For the smoke that checks a panic halts every core. System
     * identity only (SX_EPERM otherwise): shutting down is the user's, a crash
     * is not. */
    POWER_IOC_PANIC = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_POWER, 3),
    /* Makes the caller the one the ACPI power button tells, instead of the
     * kernel powering off at once (docs/kernel/POWER.md#the-power-button).
     * System identity and a descriptor opened for reading; the press is then
     * read from that descriptor as one savanxp_power_event. One watcher at a
     * time: the last caller wins. */
    POWER_IOC_WATCH_BUTTON = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_POWER, 4),
    /* Takes two kernel locks of the same rank, one inside the other, so the
     * lock order check panics and names them (kernel/lock_rank.hpp). For the
     * smoke that checks the check. System identity only, as POWER_IOC_PANIC. */
    POWER_IOC_PANIC_LOCK_ORDER = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_POWER, 5),
};

/* What a read of /dev/power returns to the button's watcher. */
enum savanxp_power_event_kind {
    SAVANXP_POWER_EVENT_BUTTON = 1,
};

struct savanxp_power_event {
    uint32_t kind;  /* enum savanxp_power_event_kind */
    uint32_t reserved;
};

/* The system clipboard, exposed as `/dev/clipboard`
 * (docs/desktop/CLIPBOARD.md).
 *
 * It lives in the kernel rather than in the window manager for one concrete
 * reason: every WM channel costs descriptors PER CLIENT against a limit of 64
 * per process (process::kMaxFileHandles), so another channel or two per client
 * would lower the ceiling on simultaneous windows. As a device node a client
 * opens it to copy or paste and closes it at once, it costs no permanent fd,
 * and processes without a window can use it too.
 *
 * The content is a SET of formats, each a name and its bytes, replaced as a
 * whole: CLIP_IOC_SET_FORMATS installs a new set or fails leaving the old one
 * intact, and a reader asks for the format it wants by name. Plain `write` and
 * `read` are the text format alone: `write` replaces the whole set with one
 * SAVANXP_CLIPBOARD_TEXT entry and `read` returns that entry from the start,
 * with no cursor (reading twice gives the same bytes), or nothing when the set
 * has no text. A set larger than the capacity is refused with ENOSPC rather
 * than truncated: pasting half a text without a word is worse than not
 * pasting.
 *
 * A descriptor is READABLE (poll's POLLIN, an object wait) while the content
 * has changed since that descriptor last called CLIP_IOC_GET_INFO; one just
 * opened has seen nothing and is readable at once. A program that follows the
 * clipboard keeps one descriptor open, asks GET_INFO and waits on it. */
#define SAVANXP_CLIPBOARD_CAPACITY (1024u * 1024u) /* bytes, all formats together */
#define SAVANXP_CLIPBOARD_MAX_FORMATS 8u
#define SAVANXP_CLIPBOARD_NAME_CAPACITY 64u /* a format name, NUL included */

/* Format names are media types, lowercase. The text format is UTF-8 with LF
 * line ends; a subsystem whose programs expect another encoding or CRLF
 * converts in its own layer, the kernel stores bytes. */
#define SAVANXP_CLIPBOARD_TEXT "text/plain;charset=utf-8"
#define SAVANXP_CLIPBOARD_URI_LIST "text/uri-list"

/* What savanxp_clipboard_info.format says about the set as a whole. */
enum savanxp_clipboard_format {
    SAVANXP_CLIPBOARD_FORMAT_EMPTY = 0,
    SAVANXP_CLIPBOARD_FORMAT_TEXT = 1,  /* the set has a SAVANXP_CLIPBOARD_TEXT entry */
    SAVANXP_CLIPBOARD_FORMAT_OTHER = 2, /* formats, none of them text */
};

enum savanxp_clipboard_ioctl {
    CLIP_IOC_GET_INFO = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_CLIPBOARD, 1),
    CLIP_IOC_CLEAR = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_CLIPBOARD, 2),
    /* struct savanxp_clipboard_set: replaces the whole set. Needs write
     * access. */
    CLIP_IOC_SET_FORMATS = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_CLIPBOARD, 3),
    /* struct savanxp_clipboard_get: one format by name. Returns the bytes
     * copied; ENOENT when the set does not have it. */
    CLIP_IOC_GET_FORMAT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_CLIPBOARD, 4),
    /* struct savanxp_clipboard_format_info: the format at `index`, in the
     * order the writer gave them (its preference). ENOENT past the last. */
    CLIP_IOC_ENUM_FORMAT = SAVANXP_IOCTL(SAVANXP_IOCTL_GROUP_CLIPBOARD, 5),
};

struct savanxp_clipboard_info {
    uint32_t length; /* bytes of the text entry, 0 without one */
    uint32_t capacity;
    uint32_t format; /* enum savanxp_clipboard_format */
    uint32_t format_count;
    /* Starts at 0 ("never written") and rises with every change, CLEAR
     * included. A client that caches it knows whether the clipboard changed
     * without reading the content again -- for instance to enable or disable
     * Paste in a menu without copying the content on every repaint. */
    uint64_t sequence;
};

/* One format of a set being written. Names are printable ASCII, unique within
 * the set. An entry may be empty (length 0). */
struct savanxp_clipboard_entry {
    char name[SAVANXP_CLIPBOARD_NAME_CAPACITY];
    uint64_t data; /* user pointer to `length` bytes */
    uint32_t length;
    uint32_t reserved0;
};

struct savanxp_clipboard_set {
    uint64_t entries; /* user pointer to `count` struct savanxp_clipboard_entry */
    uint32_t count;   /* 1..SAVANXP_CLIPBOARD_MAX_FORMATS; emptying is CLEAR */
    uint32_t reserved0;
};

struct savanxp_clipboard_get {
    char name[SAVANXP_CLIPBOARD_NAME_CAPACITY]; /* in */
    uint64_t buffer;   /* in: user pointer */
    uint32_t capacity; /* in: bytes at `buffer`; a smaller buffer gets the prefix */
    uint32_t length;   /* out: the entry's full length */
};

struct savanxp_clipboard_format_info {
    uint32_t index;  /* in */
    uint32_t length; /* out */
    char name[SAVANXP_CLIPBOARD_NAME_CAPACITY]; /* out */
};





struct savanxp_fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t buffer_size;
};

struct savanxp_fb_present_region {
    uint64_t pixels;
    uint32_t source_pitch;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

enum savanxp_gpu_backend {
    SAVANXP_GPU_BACKEND_NONE = 0,
    SAVANXP_GPU_BACKEND_VIRTIO = 1,
    SAVANXP_GPU_BACKEND_FRAMEBUFFER = 2,
};

enum savanxp_gpu_info_flags {
    SAVANXP_GPU_INFO_FLAG_IRQ_DRIVEN = 1u << 0,
    SAVANXP_GPU_INFO_FLAG_CURSOR_PLANE = 1u << 1,
    SAVANXP_GPU_INFO_FLAG_SCANOUT_ENUMERATION = 1u << 2,
    SAVANXP_GPU_INFO_FLAG_HOTPLUG_REFRESH = 1u << 3,
    SAVANXP_GPU_INFO_FLAG_ASYNC_PRESENT_EVENTS = 1u << 4,
    /* The device negotiated virgl and handed over a capset
     * (docs/roadmaps/open/VIRGL_ROADMAP.md). */
    SAVANXP_GPU_INFO_FLAG_3D = 1u << 5,
};

enum savanxp_gpu_surface_format {
    SAVANXP_GPU_SURFACE_FORMAT_INVALID = 0,
    SAVANXP_GPU_SURFACE_FORMAT_BGRX8888 = 1,
    SAVANXP_GPU_SURFACE_FORMAT_BGRA8888 = 2,
};

struct savanxp_gpu_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t buffer_size;
    uint32_t backend;
    uint32_t flags;
};

struct savanxp_gpu_present_region {
    uint64_t pixels;
    uint32_t source_pitch;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

enum savanxp_gpu_surface_flags {
    SAVANXP_GPU_SURFACE_FLAG_NONE = 0,
    SAVANXP_GPU_SURFACE_FLAG_SCANOUT = 1u << 0,
};

struct savanxp_gpu_mode {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t buffer_size;
};

struct savanxp_gpu_surface_import {
    int32_t section_handle;
    int32_t surface_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t buffer_size;
    uint32_t flags;
    /* Page-aligned byte offset of the pixel region within the section. 0 means
     * the section is pixels-only (the display surface). Non-zero lets a client
     * surface whose pixels follow a header be imported as a scanout resource. */
    uint32_t pixels_offset;
    uint32_t reserved0;
};

struct savanxp_gpu_surface_present {
    uint32_t surface_id;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

enum savanxp_gpu_connector_flags {
    SAVANXP_GPU_CONNECTOR_FLAG_MUTABLE_MODE_SETTING = 1u << 0,
    SAVANXP_GPU_CONNECTOR_FLAG_PARTIAL_PRESENT = 1u << 1,
    SAVANXP_GPU_CONNECTOR_FLAG_CURSOR_PLANE = 1u << 2,
    SAVANXP_GPU_CONNECTOR_FLAG_SCANOUT_ENUMERATION = 1u << 3,
    SAVANXP_GPU_CONNECTOR_FLAG_HOTPLUG_REFRESH = 1u << 4,
    SAVANXP_GPU_CONNECTOR_FLAG_ASYNC_PRESENT_EVENTS = 1u << 5,
    SAVANXP_GPU_CONNECTOR_FLAG_SAFE_MODE = 1u << 6,
};

struct savanxp_gpu_connector_properties {
    uint32_t flags;
    uint32_t active_scanout_id;
    uint32_t preferred_width;
    uint32_t preferred_height;
    uint32_t batch_capacity;
    uint32_t max_dirty_rects;
    /* The largest mode GPU_IOC_SET_MODE may accept, and how many bytes one
     * frame of it may take (32 bpp, pitch included): a mode inside both limits
     * is worth trying, one outside them is refused. Without
     * SAVANXP_GPU_CONNECTOR_FLAG_MUTABLE_MODE_SETTING they are the current
     * mode. Display Properties builds its list of modes from them
     * (docs/desktop/DISPLAY_PROPERTIES.md). */
    uint32_t max_width;
    uint32_t max_height;
    uint32_t max_bytes;
    uint32_t reserved;
};

/* 3D (virgl) -------------------------------------------------------------
 *
 * Every call is synchronous: it returns once the host has finished it, so a
 * TRANSFER_FROM_HOST has landed in the backing section when the ioctl returns.
 * Contexts and resources belong to the calling process and are destroyed when
 * it exits. A device reset loses them all: every later call on a lost context
 * fails with SX_EIO, and the caller is expected to fall back to software. */

/* The largest command buffer one GPU_IOC_3D_SUBMIT carries. */
#define SAVANXP_GPU_3D_MAX_SUBMIT_BYTES 32704u
/* How many bytes of capset a GPU_IOC_3D_GET_CAPSET may return. */
#define SAVANXP_GPU_3D_MAX_CAPSET_BYTES 4096u

struct savanxp_gpu_3d_capset {
    uint32_t capset_id;      /* out: 1 virgl, 2 virgl2 */
    uint32_t capset_version; /* out */
    uint32_t size;           /* in: capacity of data; out: bytes written */
    uint32_t reserved;
    uint64_t data;           /* user buffer */
};

struct savanxp_gpu_3d_context {
    uint32_t context_id;     /* out */
    uint32_t reserved;
    char debug_name[32];     /* in: shown in the host's virgl debug output */
};

/* A virgl resource. target, format, bind and the rest are Gallium's values
 * (PIPE_TEXTURE_2D, VIRGL_FORMAT_*, VIRGL_BIND_*), passed through unchanged.
 * The backing is a page-aligned range of a section the caller holds; it is
 * where TRANSFER_TO_HOST reads from and TRANSFER_FROM_HOST writes to. With
 * backing_size 0 the resource has none (a depth buffer): it can be drawn to
 * and sampled, never transferred. */
struct savanxp_gpu_3d_resource {
    uint32_t context_id;
    uint32_t resource_id;    /* out */
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    int32_t section_handle;
    uint32_t section_offset; /* page-aligned */
    uint32_t backing_size;   /* bytes, rounded up to whole pages; 0 for none */
    uint32_t reserved;
};

struct savanxp_gpu_3d_resource_ref {
    uint32_t context_id;
    uint32_t resource_id;
};

struct savanxp_gpu_3d_submit {
    uint32_t context_id;
    uint32_t size;           /* bytes, a multiple of 4, at most MAX_SUBMIT_BYTES */
    uint64_t commands;       /* user buffer holding the virgl command stream */
};

enum savanxp_gpu_3d_transfer_direction {
    SAVANXP_GPU_3D_TRANSFER_TO_HOST = 0,
    SAVANXP_GPU_3D_TRANSFER_FROM_HOST = 1,
};

struct savanxp_gpu_3d_transfer {
    uint32_t context_id;
    uint32_t resource_id;
    uint32_t direction;      /* enum savanxp_gpu_3d_transfer_direction */
    uint32_t level;
    uint32_t x;
    uint32_t y;
    uint32_t z;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t stride;
    uint32_t layer_stride;
    uint64_t offset;         /* byte offset in the backing */
};

struct savanxp_gpu_dirty_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
};

enum savanxp_gpu_surface_present_batch_flags {
    SAVANXP_GPU_SURFACE_PRESENT_BATCH_FLAG_NONE = 0,
    SAVANXP_GPU_SURFACE_PRESENT_BATCH_FLAG_FULL_SURFACE = 1u << 0,
};

#define SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS 32u

struct savanxp_gpu_surface_present_batch {
    uint32_t surface_id;
    uint32_t rect_count;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t present_cookie;
    struct savanxp_gpu_dirty_rect rects[SAVANXP_GPU_SURFACE_PRESENT_BATCH_MAX_RECTS];
};

enum savanxp_gpu_scanout_flags {
    SAVANXP_GPU_SCANOUT_FLAG_ENABLED = 1u << 0,
    SAVANXP_GPU_SCANOUT_FLAG_ACTIVE = 1u << 1,
    SAVANXP_GPU_SCANOUT_FLAG_PRIMARY = 1u << 2,
    SAVANXP_GPU_SCANOUT_FLAG_PREFERRED = 1u << 3,
};

struct savanxp_gpu_scanout_info {
    uint32_t scanout_id;
    uint32_t flags;
    uint32_t native_width;
    uint32_t native_height;
    uint32_t preferred_width;
    uint32_t preferred_height;
    uint32_t active_width;
    uint32_t active_height;
};

struct savanxp_gpu_scanout_state {
    uint32_t count;
    uint32_t active_scanout_id;
    struct savanxp_gpu_scanout_info scanouts[16];
};

struct savanxp_gpu_cursor_image {
    uint64_t pixels;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t hotspot_x;
    uint32_t hotspot_y;
};

enum savanxp_cursor_shape {
    SAVANXP_CURSOR_ARROW = 0,
    SAVANXP_CURSOR_WAIT,
    SAVANXP_CURSOR_TEXT,
    SAVANXP_CURSOR_MOVE,
    SAVANXP_CURSOR_RESIZE_H,
    SAVANXP_CURSOR_RESIZE_V,
    SAVANXP_CURSOR_UNAVAILABLE,
    SAVANXP_CURSOR_LINK,
    SAVANXP_CURSOR_RESIZE_NWSE,
    SAVANXP_CURSOR_RESIZE_NESW,
    SAVANXP_CURSOR_SHAPE_COUNT,
};

struct savanxp_gpu_cursor_position {
    uint32_t x;
    uint32_t y;
    uint32_t visible;
    uint32_t shape; /* enum savanxp_cursor_shape */
};

enum savanxp_gpu_present_timeline_flags {
    SAVANXP_GPU_PRESENT_TIMELINE_FLAG_DEGRADED = 1u << 0,
    SAVANXP_GPU_PRESENT_TIMELINE_FLAG_TARGET_FAILED = 1u << 1,
};

struct savanxp_gpu_present_timeline {
    uint64_t submitted_sequence;
    uint64_t retired_sequence;
    uint32_t pending_count;
    uint32_t flags;
};

struct savanxp_gpu_present_wait {
    uint64_t target_sequence;
    uint64_t retired_sequence;
    uint32_t pending_count;
    uint32_t flags;
};

struct savanxp_gpu_stats {
    uint64_t present_enqueued;
    uint64_t present_completed;
    uint64_t present_coalesced;
    uint64_t pending_depth_max;
    uint64_t transfer_stage_submitted;
    uint64_t transfer_stage_ticks;
    uint64_t flush_stage_submitted;
    uint64_t flush_stage_ticks;
    uint64_t scanout_stage_submitted;
    uint64_t scanout_stage_ticks;
    uint64_t sync_command_submitted;
    uint64_t sync_command_ticks;
    uint64_t wait_command_polls;
    uint64_t wait_command_ticks;
    uint64_t wait_surface_polls;
    uint64_t wait_surface_ticks;
    uint64_t wait_idle_polls;
    uint64_t wait_idle_ticks;
    uint64_t wait_pending_slot_polls;
    uint64_t wait_pending_slot_ticks;
    uint64_t command_timeouts;
    uint64_t surface_timeouts;
    uint64_t idle_timeouts;
    uint64_t pending_slot_timeouts;
    uint64_t resource_timeouts;
    uint64_t irq_notifications;
    uint64_t irq_config_events;
    uint64_t command_completions;
    uint64_t recovery_attempts;
    uint64_t recovery_successes;
    uint64_t degraded_entries;
    uint64_t scanout_refreshes;
    uint64_t cursor_updates;
    uint64_t cursor_moves;
    uint64_t wait_present_polls;
    uint64_t wait_present_ticks;
    uint64_t present_wait_timeouts;
    uint64_t present_end_to_end_ticks;
    uint64_t present_end_to_end_samples;
    uint64_t present_end_to_end_max_ticks;
};

#define SAVANXP_GPU_CLIENT_SURFACE_MAGIC 0x53584746u
#define SAVANXP_GPU_CLIENT_SURFACE_VERSION_1 1u
#define SAVANXP_GPU_CLIENT_SURFACE_VERSION_2 2u
#define SAVANXP_GPU_CLIENT_SURFACE_VERSION_3 3u
/* v4: los pedidos del cliente al WM (cursor, size hint, launch) y el pedido de
 * cierre viajan en el header en vez de por descriptores propios. Ver
 * wm/wm_protocol.h. */
#define SAVANXP_GPU_CLIENT_SURFACE_VERSION_4 4u
/* v5: the launch queue left the header -- a client starts programs itself
 * (protocol v5, wm/wm_protocol.h) -- so the requests that follow it moved. */
#define SAVANXP_GPU_CLIENT_SURFACE_VERSION_5 5u
#define SAVANXP_GPU_CLIENT_BATCH_CAPACITY 8u
#define SAVANXP_GPU_CLIENT_BATCH_MAX_RECTS 32u

struct savanxp_gpu_dirty_rect_batch {
    uint64_t submit_sequence;
    uint32_t rect_count;
    uint32_t flags;
    struct savanxp_gpu_dirty_rect rects[SAVANXP_GPU_CLIENT_BATCH_MAX_RECTS];
};

enum savanxp_audio_backend {
    SAVANXP_AUDIO_BACKEND_NONE = 0,
    SAVANXP_AUDIO_BACKEND_VIRTIO = 1,
    SAVANXP_AUDIO_BACKEND_AC97 = 2,
    SAVANXP_AUDIO_BACKEND_HDA = 3,
};

#define SAVANXP_AUDIO_PLAYBACK 0x0001u
#define SAVANXP_AUDIO_CAPTURE 0x0002u
#define SAVANXP_AUDIO_AVAILABLE 0x0004u
#define SAVANXP_AUDIO_SELECTED 0x0008u
#define SAVANXP_AUDIO_DIGITAL 0x0010u
#define SAVANXP_AUDIO_JACK 0x0020u
#define SAVANXP_AUDIO_PRESENCE_VALID 0x0040u
#define SAVANXP_AUDIO_CONNECTED 0x0080u
#define SAVANXP_AUDIO_HEADPHONES 0x0100u
#define SAVANXP_AUDIO_PRESENCE_CAPABLE 0x0200u
#define SAVANXP_AUDIO_MAX_ENDPOINTS 32u

/* Stable hardware identity, independent of enumeration order. A connector is
 * an endpoint; device_id groups the connectors of a controller/codec. Names
 * are UTF-8 with a terminating NUL. SELECTED describes effective state. */
struct savanxp_audio_endpoint {
    uint64_t id;
    uint64_t device_id;
    uint32_t flags;
    uint32_t backend;
    char name[48];
    char device_name[48];
};
struct savanxp_audio_endpoint_query {
    uint32_t index;
    uint32_t reserved;
    struct savanxp_audio_endpoint endpoint;
};
struct savanxp_audio_endpoint_selection {
    uint64_t id;
    uint32_t direction; /* PLAYBACK or CAPTURE, not a mask */
    uint32_t reserved;
};

struct savanxp_audio_info {
    uint32_t sample_rate_hz;
    uint32_t channels;
    uint32_t bits_per_sample;
    uint32_t frame_bytes;
    uint32_t period_bytes;
    uint32_t buffer_bytes;
    uint32_t backend;
    uint32_t flags;
};

/* CAPTURE_READ is nonblocking and transfers exactly one capture period.
 * START/READ/STOP need read access and the independent capture owner slot;
 * control-only opens and playback continue without contending for that slot. */
struct savanxp_audio_capture_read {
    uint64_t buffer;
    uint32_t byte_count;
    uint32_t reserved;
};
struct savanxp_audio_capture_state {
    uint32_t volume;
    uint32_t muted;
    uint16_t peak_left;
    uint16_t peak_right;
    uint32_t active;
};

enum savanxp_input_event_type {
    SAVANXP_INPUT_EVENT_KEY_DOWN = 1,
    SAVANXP_INPUT_EVENT_KEY_UP = 2,
    SAVANXP_INPUT_EVENT_RESIZED = 3,
};

#define SAVANXP_DESKTOP_LAUNCH_PATH_CAPACITY 192u

/* Launch flags: what a program declares about itself in its .sxe
 * (SXE_TAG_LAUNCH_FLAGS), sent to the WM in the hello of protocol v5
 * (savanxp_wm_hello), so the WM does not have to know a catalog of
 * applications. They describe the program, never a piece of the shell: the
 * shell's own windows are window roles. */
#define SAVANXP_DESKTOP_LAUNCH_FLAG_NONE 0x00000000u
/* The program renders at a low resolution and uses composited fullscreen
 * (F11): the WM sizes its surface for that when it connects. */
#define SAVANXP_DESKTOP_LAUNCH_FLAG_FULLSCREEN 0x00000001u

/* Estilo de ventana: propiedades de la VENTANA de un programa, no de su
 * lanzamiento. El WM las lee del .sxe del binario al crear la ventana, por el
 * mismo camino que el titulo y el accent (SXE_TAG_WINDOW_FLAGS en
 * include/sxe/sxe_format.h), asi que valen sin importar quien lo lanzo -- el
 * launcher, la shell o una asociacion de archivo. */
#define SAVANXP_WM_WINDOW_STYLE_NONE 0x00000000u

/*
 * La ventana tiene TAMANO FIJO: el usuario no la redimensiona. Los bordes no
 * agarran y el boton de maximizar se dibuja deshabilitado.
 *
 * Es para el programa cuyo layout no tiene como estirarse -- un tablero de
 * celdas, un teclado de calculadora --, que en una ventana mas grande no gana
 * nada y deja un margen vacio alrededor del contenido.
 *
 * NO congela el tamano: lo que prohibe es que lo cambie el USUARIO. El programa
 * sigue pidiendo el suyo con gfx_request_content_size, y en una ventana fija el
 * WM le hace caso TODAS las veces y no solo la primera -- la razon por la que
 * el size hint es de una sola vez es no pelearle la geometria al usuario, y
 * aca el usuario no tiene ninguna que defender. Es lo que permite que el
 * buscaminas cambie de nivel y la ventana lo siga.
 */
#define SAVANXP_WM_WINDOW_STYLE_FIXED_SIZE 0x00000001u

/* The single optional argument gfx_desktop_launch_arg passes as argv[1]:
 * enough for "open this file". */
#define SAVANXP_DESKTOP_LAUNCH_ARG_CAPACITY 192u

/* Pedido de cierre del WM al cliente (bit de savanxp_gpu_client_surface_header
 * .flags). El WM lo prende y despues senala el evento de wake. */
#define SAVANXP_GPU_CLIENT_SURFACE_FLAG_SHUTDOWN 0x00000001u
#define SAVANXP_GPU_CLIENT_SURFACE_FLAG_FULLSCREEN 0x00000002u
/* Own-window input routing, published with the desktop pointer sequence. */
#define SAVANXP_GPU_CLIENT_SURFACE_FLAG_KEY_FOCUS 0x00000004u
#define SAVANXP_GPU_CLIENT_SURFACE_FLAG_POINTER_HIT 0x00000008u

/*
 * Client requests to the WM, inside the surface header (since v4). They used
 * to be three pipes per window; as a section they cost the WM no descriptor.
 * The client writes and then sets the submit event, the same one it uses for
 * frames. The WM treats all of it as hostile memory: copy, validate, and only
 * then use.
 *
 * cursor_shape: the last shape asked for (enum savanxp_cursor_shape). State,
 * not a queue: 0 is the arrow, which is also "no request".
 *
 * size_hint_*: the client-area size (the "content") the program asks for its
 * window. A SUGGESTION: the WM clamps it to the surface capacity and ignores
 * it once the window has left its launch geometry (maximized, fullscreen or
 * resized by hand), because from then on the user decides. It exists because
 * the program knows the natural size of its window -- it is its layout --,
 * not the WM. Seqlock: the client makes size_hint_sequence odd, writes width
 * and height and makes it even again; the WM serves each new even value once,
 * and only the latest.
 *
 * Launching is not a request: since protocol v5 a client starts programs
 * itself and they connect on their own.
 */
/*
 * Owned windows (docs/desktop/OWNED_WINDOWS.md). A process has ONE connection
 * with the WM -- these channels -- and may own several windows: the main one
 * (id 0) and up to SAVANXP_WM_MAX_OWNED_WINDOWS owned windows, whose id is
 * chosen by the client. Creating one is a request through the MAIN window's
 * header; its surface arrives as a section handle on the event pipe's handle
 * queue (SAVANXP_SYS_PIPE_SEND_HANDLE), and its events arrive on the same pipe
 * with its id in savanxp_wm_event.window_id.
 */
#define SAVANXP_WM_MAX_OWNED_WINDOWS 8u
#define SAVANXP_WM_WINDOW_TITLE_CAPACITY 64u

enum savanxp_wm_window_action {
    SAVANXP_WM_WINDOW_ACTION_NONE = 0,
    /* Crear la ventana `window_id`. Respuesta 0: el handle de la seccion quedo
     * en la cola del pipe de eventos y hay que recibirlo. */
    SAVANXP_WM_WINDOW_ACTION_OPEN = 1,
    /* Destruirla. Cerrar una que no existe no es error. */
    SAVANXP_WM_WINDOW_ACTION_CLOSE = 2,
    /* The task list for a client that is not the shell (a Task Manager's
     * Applications tab). Reply 0: the handle of a section of its own holding a
     * savanxp_wm_window_list (wm/wm_shell_protocol.h) is queued on the event
     * pipe, as for OPEN. The WM keeps it up to date under the list's seqlock;
     * asking again sends nothing new and answers 0. window_id is unused. */
    SAVANXP_WM_WINDOW_ACTION_TASK_LIST = 3,
    /* Bring task `window_id` (an id from the list) to the front, restoring it
     * if minimized. -ENOENT when there is no such task. */
    SAVANXP_WM_WINDOW_ACTION_TASK_ACTIVATE = 4,
    /* Ask task `window_id` to close, as its X button does. Only the same user
     * (real uid) or the system may: -EPERM otherwise, -ENOENT when there is no
     * such task. A task that does not close is flagged NOT_RESPONDING. */
    SAVANXP_WM_WINDOW_ACTION_TASK_CLOSE = 5,
    /* Change the screen's resolution to `width` x `height` (32 bpp): the mode
     * windows are laid out on from then on. The shell's surfaces follow it and
     * every window is kept on the screen. -EINVAL outside the session's
     * limits, -EIO when the adapter refuses the mode (the previous one stays).
     * Only from a main window. window_id is unused. Not persisted: whoever
     * asks saves it (docs/desktop/DISPLAY_PROPERTIES.md). */
    SAVANXP_WM_WINDOW_ACTION_SET_DISPLAY_MODE = 6,
    /* Main window fullscreen at desktop resolution; width is 0/1 (off/on). */
    SAVANXP_WM_WINDOW_ACTION_SET_FULLSCREEN = 7,
    /* The user changed a setting every window draws with: `width` is a mask
     * of SAVANXP_WM_SETTINGS_*. The WM applies it to what it draws itself
     * and sends a SAVANXP_WM_EVENT_SETTINGS record to every process with a
     * window, the asker included. Whoever asks saved the setting first. Only
     * from a main window; -EINVAL for an empty or unknown mask. */
    SAVANXP_WM_WINDOW_ACTION_SETTINGS_CHANGED = 8,
};

/* What changed (SAVANXP_WM_WINDOW_ACTION_SETTINGS_CHANGED,
 * savanxp_wm_settings_event.changed). */
#define SAVANXP_WM_SETTINGS_FONTS 0x00000001u /* appearance.cfg: the interface faces (sxfont/ui.h) */
#define SAVANXP_WM_SETTINGS_ALL 0x00000001u

/*
 * Window roles (docs/desktop/DESKTOP_ARCHITECTURE.md#window-roles). A role is a
 * property of the window, asked for when it is created. Only the shell client
 * may ask for a PANEL; any application may ask for a POPUP owned by its main
 * window, a context menu (docs/desktop/DESKTOP_ICONS.md). The shell's main
 * window is the background, which is granted when the WM starts the shell,
 * never requested.
 */
enum savanxp_wm_window_role {
    /* An owned window (a dialog): framed, above its owner. */
    SAVANXP_WM_WINDOW_ROLE_NORMAL = 0,
    /* Anchored to a screen edge, full width, above normal windows and below a
     * fullscreen app. Its strip is reserved: maximized windows stay out of it.
     * `height` is the strip's thickness; `width`, `x` and `y` are ignored. */
    SAVANXP_WM_WINDOW_ROLE_PANEL = 1,
    /* Frameless, above panels, at `x`,`y` (clamped to the display): screen
     * coordinates for the shell, the owner's client area for an application,
     * whose popup stacks above its owner. Never takes keyboard focus. */
    SAVANXP_WM_WINDOW_ROLE_POPUP = 2,
};

/* role_flags for SAVANXP_WM_WINDOW_ROLE_NORMAL. A modeless window
 * (CreateDialog's, not DialogBox's): framed and above its owner like a
 * dialog, but the owner stays enabled and a click on the owner makes the
 * owner active (docs/desktop/OWNED_WINDOWS.md#modeless-windows). */
#define SAVANXP_WM_WINDOW_MODELESS 0x00000001u

/* role_flags for SAVANXP_WM_WINDOW_ROLE_PANEL: the edge it sits on. */
#define SAVANXP_WM_PANEL_EDGE_BOTTOM 0x00000000u
#define SAVANXP_WM_PANEL_EDGE_TOP 0x00000001u

/* role_flags for SAVANXP_WM_WINDOW_ROLE_POPUP. A press outside every window of
 * the popup's process asks the process to close it, through the same
 * SAVANXP_GPU_CLIENT_SURFACE_FLAG_SHUTDOWN a dialog's close button uses. The
 * press still reaches whatever it landed on. A press on another window of the
 * same process does not dismiss: that process decides what it means. */
#define SAVANXP_WM_POPUP_DISMISS_ON_OUTSIDE 0x00000001u

/*
 * The largest mode a session switches to (Display Properties,
 * SAVANXP_WM_WINDOW_ACTION_SET_DISPLAY_MODE). Memory that has to hold a whole
 * screen -- compositord's display section, windowd's own surface, the desktop's
 * background and taskbar -- is allocated for it when the session starts, since
 * sections are backed when created. A larger boot mode raises it to that mode.
 * docs/desktop/DISPLAY_PROPERTIES.md.
 */
#define SAVANXP_DISPLAY_SESSION_MAX_WIDTH 1920u
#define SAVANXP_DISPLAY_SESSION_MAX_HEIGHT 1200u

struct savanxp_wm_window_request {
    uint32_t action; /* enum savanxp_wm_window_action */
    uint32_t window_id;
    uint32_t width;  /* client area, like the size hint */
    uint32_t height;
    char title[SAVANXP_WM_WINDOW_TITLE_CAPACITY];
    /* Appended after v4 shipped. The header only grows at its end and clients
     * read every offset from it, so a client built before this still maps the
     * surface; it never writes these fields, which stay 0 = NORMAL. */
    uint32_t role; /* enum savanxp_wm_window_role */
    uint32_t role_flags;
    int32_t x;
    int32_t y;
};

/*
 * Presentation: the title, icon, accent and style a window declares about
 * itself (docs/desktop/DESKTOP_ARCHITECTURE.md#presentation-comes-from-the-
 * client). The client runtime fills it from the program's own .sxe before the
 * first frame, under a seqlock like the size hint: `sequence` odd while it is
 * being written. The WM copies each new even value once and never reads
 * files. A client that publishes nothing gets its file name as the title and
 * the generic icon.
 */
#define SAVANXP_WM_PRESENTATION_TITLE_CAPACITY 32u
#define SAVANXP_WM_PRESENTATION_ICON_EXTENT 16u
#define SAVANXP_WM_PRESENTATION_HAS_ACCENT 0x00000001u
/* The whole title is in the header's long_title tail; `title` holds it cut
 * to fit, for a WM that predates the tail. Set by the client runtime. */
#define SAVANXP_WM_PRESENTATION_HAS_LONG_TITLE 0x00000002u

struct savanxp_wm_presentation {
    uint32_t sequence;     /* written only by the client */
    uint32_t flags;        /* SAVANXP_WM_PRESENTATION_* */
    uint32_t accent;       /* 0x00RRGGBB, valid with _HAS_ACCENT */
    uint32_t window_style; /* SAVANXP_WM_WINDOW_STYLE_* */
    uint32_t icon_extent;  /* 0 = no icon, else SAVANXP_WM_PRESENTATION_ICON_EXTENT */
    uint32_t reserved;
    char title[SAVANXP_WM_PRESENTATION_TITLE_CAPACITY];
    uint32_t icon_pixels[SAVANXP_WM_PRESENTATION_ICON_EXTENT * SAVANXP_WM_PRESENTATION_ICON_EXTENT]; /* BGRA8888 */
};

struct savanxp_wm_client_requests {
    uint32_t cursor_shape;
    uint32_t size_hint_width;
    uint32_t size_hint_height;
    uint32_t size_hint_sequence;
    /* Un pedido de ventana a la vez, con el mismo seqlock que el size hint: el
     * cliente pone window_sequence en impar, escribe `window` y lo vuelve a par.
     * El WM atiende cada valor par nuevo una vez, escribe el resultado en
     * window_reply_status (0 o -errno), copia la secuencia a
     * window_reply_sequence y senala el wake. Solo el header de la ventana
     * PRINCIPAL se lee; en el de una ventana con dueno se ignora. */
    uint32_t window_sequence;      /* lo escribe solo el cliente */
    uint32_t window_reply_sequence; /* lo escribe solo el WM */
    int32_t window_reply_status;    /* lo escribe solo el WM */
    uint32_t window_reserved;
    struct savanxp_wm_window_request window;
    /* What the window says about itself, published by the client (appended
     * after v4 shipped, like the window roles). */
    struct savanxp_wm_presentation presentation;
    /* Pointer capture (appended like the presentation): 1 while the client
     * wants relative motion instead of a cursor. Honoured only while its main
     * window is the active one, and dropped the moment it is not; the WM then
     * hides the cursor and sends SAVANXP_WM_EVENT_POINTER_MOTION records. One
     * word written whole, so it needs no seqlock. */
    uint32_t pointer_capture;
    /* A close the WM asked for and the program turned down: its user
     * answered Cancel to "save changes?". The client adds one; the WM then
     * drops the request (SAVANXP_GPU_CLIENT_SURFACE_FLAG_SHUTDOWN and the
     * not-responding wait), and a session that was ending is not ended
     * (docs/kernel/POWER.md). One word written whole, like the capture. */
    uint32_t close_declined;
};

/* A window client's desktop pointer snapshot, published by windowd even
 * outside the window. Coordinates are desktop pixels; origin is the client
 * area's top-left. No keyboard state is exposed. sequence is a seqlock. */
#define SAVANXP_WM_DESKTOP_POINTER_MAGIC 0x31525450u /* PTR1 */
struct savanxp_wm_desktop_pointer {
    uint32_t sequence;
    int32_t x, y;
    int32_t origin_x, origin_y;
    uint32_t buttons;
    uint32_t width, height;
};

/* A window title longer than the presentation's 31 characters, written under
 * the presentation's seqlock together with SAVANXP_WM_PRESENTATION_HAS_LONG_TITLE.
 * It lives at the end of the header because the presentation sits in the
 * middle of the requests, where it cannot grow. */
#define SAVANXP_WM_LONG_TITLE_CAPACITY 128u
struct savanxp_wm_long_title {
    char text[SAVANXP_WM_LONG_TITLE_CAPACITY];
};

/*
 * Drag and drop (docs/desktop/DRAG_AND_DROP.md). The source leaves its
 * formats in /dev/dragdata, sets `effects`, then adds one to
 * `start_sequence` while the left button is held; windowd then sends the
 * windows under the pointer SAVANXP_WM_EVENT_DRAG records. A target answers
 * each ENTER and OVER by writing the drag's number in `reply_drag` and the
 * effect it would take there in `reply_effect` (0: none), in the header of
 * the window the record went to. windowd only reads these fields.
 */
#define SAVANXP_DRAG_EFFECT_COPY 0x00000001u
#define SAVANXP_DRAG_EFFECT_MOVE 0x00000002u
#define SAVANXP_DRAG_EFFECT_LINK 0x00000004u
#define SAVANXP_DRAG_EFFECTS (SAVANXP_DRAG_EFFECT_COPY | SAVANXP_DRAG_EFFECT_MOVE | SAVANXP_DRAG_EFFECT_LINK)

struct savanxp_wm_drag {
    uint32_t start_sequence; /* the source: one more starts a drag */
    uint32_t effects;        /* the source: SAVANXP_DRAG_EFFECT_* it allows */
    uint32_t reply_drag;     /* a target: the drag it answers */
    uint32_t reply_effect;   /* a target: the effect it would take, 0 for none */
};

/* The WM's close requests, counted. windowd adds one to `request` each time
 * it asks the window to close, before SAVANXP_GPU_CLIENT_SURFACE_FLAG_SHUTDOWN
 * goes from clear to set. A client that turned a close down tells the next
 * request from the one it answered by this number, even when the WM dropped
 * the flag and set it again before the client looked. Written only by the WM. */
struct savanxp_wm_close {
    uint32_t request;
    uint32_t reserved;
};

struct savanxp_gpu_client_surface_header {
    uint32_t magic;
    uint32_t pixels_offset;
    struct savanxp_fb_info info;
    uint32_t version;
    uint32_t flags; /* SAVANXP_GPU_CLIENT_SURFACE_FLAG_*, los escribe el WM */
    uint32_t pixel_format;
    uint32_t reserved0;
    uint32_t command_offset;
    uint32_t batch_capacity;
    uint32_t rect_capacity;
    uint32_t reserved1;
    uint64_t submit_sequence;
    uint64_t retired_sequence;
    uint64_t composed_sequence;
    struct savanxp_wm_client_requests requests;
    /* Optional v5 tail, identified by reserved1 == DESKTOP_POINTER_MAGIC.
     * Existing field offsets and the pixel/command offsets stay valid. */
    struct savanxp_wm_desktop_pointer desktop_pointer;
    /* Appended after the pointer. The WM sizes the header and puts the
     * commands after it, and a client checks command_offset >= the header it
     * was built with, so one built before this simply never writes here. */
    struct savanxp_wm_long_title long_title;
    /* Appended after the long title, the same way. */
    struct savanxp_wm_drag drag;
    /* Appended after the drag, the same way. */
    struct savanxp_wm_close close;
};

enum savanxp_mouse_button {
    SAVANXP_MOUSE_BUTTON_LEFT = 1u << 0,
    SAVANXP_MOUSE_BUTTON_RIGHT = 1u << 1,
    SAVANXP_MOUSE_BUTTON_MIDDLE = 1u << 2,
};

/* Flags de savanxp_mouse_event.flags.
 *
 * SAVANXP_MOUSE_FLAG_ABSOLUTE: absolute_x/absolute_y traen la posicion
 * verdadera del puntero y hay que asignarlas, no sumarles el delta. Solo lo
 * pone un dispositivo absoluto (virtio-tablet). */
enum savanxp_mouse_event_flag {
    SAVANXP_MOUSE_FLAG_ABSOLUTE = 1u << 0,
};

enum savanxp_key_code {
    SAVANXP_KEY_NONE = 0,
    SAVANXP_KEY_BACKSPACE = 8,
    SAVANXP_KEY_TAB = 9,
    SAVANXP_KEY_ENTER = 13,
    SAVANXP_KEY_ESC = 27,
    SAVANXP_KEY_UP = 256,
    SAVANXP_KEY_DOWN = 257,
    SAVANXP_KEY_LEFT = 258,
    SAVANXP_KEY_RIGHT = 259,
    SAVANXP_KEY_SHIFT = 260,
    SAVANXP_KEY_CTRL = 261,
    SAVANXP_KEY_ALT = 262,
    SAVANXP_KEY_CAPSLOCK = 263,
    SAVANXP_KEY_HOME = 264,
    SAVANXP_KEY_END = 265,
    SAVANXP_KEY_PAGE_UP = 266,
    SAVANXP_KEY_PAGE_DOWN = 267,
    SAVANXP_KEY_INSERT = 268,
    SAVANXP_KEY_DELETE = 269,
    SAVANXP_KEY_F1 = 270,
    SAVANXP_KEY_F2 = 271,
    SAVANXP_KEY_F3 = 272,
    SAVANXP_KEY_F4 = 273,
    SAVANXP_KEY_F5 = 274,
    SAVANXP_KEY_F6 = 275,
    SAVANXP_KEY_F7 = 276,
    SAVANXP_KEY_F8 = 277,
    SAVANXP_KEY_F9 = 278,
    SAVANXP_KEY_F10 = 279,
    SAVANXP_KEY_F11 = 280,
    SAVANXP_KEY_F12 = 281,
    SAVANXP_KEY_PRINT_SCREEN = 282,
    SAVANXP_KEY_PAUSE = 283,
    SAVANXP_KEY_NUMLOCK = 284,
    SAVANXP_KEY_SCROLLLOCK = 285,
    SAVANXP_KEY_SUPER = 286,
    SAVANXP_KEY_MENU = 287,
    SAVANXP_KEY_ALT_GR = 288,
};

/* Estado de los modificadores en el instante del evento. El kernel ya lo
 * calculaba para su input::KeyEvent y lo perdia al cruzar a userland, asi que
 * cada consumidor terminaba haciendo lo que hacia el WM: seguir Ctrl a mano
 * por los KEY_DOWN/KEY_UP de SAVANXP_KEY_CTRL. Ese seguimiento a mano se
 * desincroniza en cuanto se pierde un KEY_UP -- soltar Ctrl con el foco en
 * otra ventana deja al modificador trabado --, y el estado real lo tiene el
 * driver. include/kernel/input.hpp deriva sus ModifierFlags de estos valores,
 * asi que no pueden divergir. */
enum savanxp_key_modifier {
    SAVANXP_KEY_MOD_SHIFT = 1u << 0,
    SAVANXP_KEY_MOD_CTRL = 1u << 1,
    SAVANXP_KEY_MOD_ALT = 1u << 2,
    SAVANXP_KEY_MOD_ALT_GR = 1u << 3,
    SAVANXP_KEY_MOD_CAPS_LOCK = 1u << 4,
    SAVANXP_KEY_MOD_NUM_LOCK = 1u << 5,
    SAVANXP_KEY_MOD_SCROLL_LOCK = 1u << 6,
    /* Not a modifier: the key was already down, so this KEY_DOWN is the
     * keyboard's own repeat, not a press. Something that must act once per
     * press, as the elevation prompt does, ignores it. */
    SAVANXP_KEY_MOD_REPEAT = 1u << 7,
    SAVANXP_KEY_MOD_SUPER = 1u << 8,
};

/* A key event. `ascii` keeps its old name but holds the character the key
 * typed as a Unicode code point (ñ is 0xF1, € 0x20AC), or 0; a key with no
 * SAVANXP_KEY_* name of its own has that character as its key code too
 * (docs/kernel/INPUT.md#the-character-a-key-types). */
struct savanxp_input_event {
    uint32_t type;
    uint32_t key;
    int32_t ascii;
    uint32_t modifiers; /* enum savanxp_key_modifier */
};

/* Ticks de rueda acumulados desde el evento anterior. Positivo = lejos del
 * usuario (el contenido sube, el indice de una lista baja), misma convencion
 * que REL_WHEEL de evdev. Cero en un mouse sin rueda, y cero en la mayoria de
 * los eventos de un mouse con rueda: es un campo esporadico, no un estado.
 *
 * Va como int32_t y no como un flag porque la magnitud importa -- un tick es
 * un tick, pero perderlos no se recupera, mientras que un delta de movimiento
 * perdido se reubica solo: absolute_x/absolute_y traen la posicion verdadera
 * del puntero y el consumidor la asigna. Por eso la rueda se SUMA en todo el
 * camino (cola del kernel, coalescencia del WM) en vez de pisarse. */
struct savanxp_mouse_event {
    int32_t delta_x;
    int32_t delta_y;
    int32_t wheel;
    uint32_t buttons;
    /* Posicion del puntero en la pantalla, en pixeles, presente solo si flags
     * trae SAVANXP_MOUSE_FLAG_ABSOLUTE. Sin el flag, x/y no se tocan.
     *
     * Un puntero absoluto (virtio-tablet) es la verdad: el host la manda y no
     * depende de lo que el invitado haya acumulado. Un delta de movimiento
     * perdido -- cola llena, evento descartado -- es posicion que no vuelve,
     * porque despues de la frontera del kernel el consumidor solo suma. Por eso
     * la posicion viaja entera: el que aplica un evento con el flag pone
     * absolute_x/y en vez de sumarle el delta, y un delta perdido se corrige en
     * el proximo evento en vez decorrerse para siempre. Un puntero relativo
     * (PS/2) no tiene posicion que mandar y no pone el flag. */
    int32_t absolute_x;
    int32_t absolute_y;
    uint32_t flags;
};

/* Pointer event delivered by the compositor to a windowed client over its
 * event pipe (wm/wm_protocol.h). x,y are relative to the top-left of the
 * client's own surface (already accounting for window frame and position), so
 * apps can hit-test in their local coordinate space and stay aligned with the
 * system cursor the compositor draws. These are already absolute, so this one
 * needs no savanxp_mouse_event_flag: it is built by the compositor from the
 * cursor position it already resolved, not read off a device. */
struct savanxp_gui_pointer_event {
    int32_t x;
    int32_t y;
    int32_t wheel; /* mismo significado y signo que savanxp_mouse_event.wheel */
    uint32_t buttons;
};

/* Relative pointer motion for a client that captured the pointer
 * (savanxp_wm_client_requests.pointer_capture): how far the mouse moved since
 * the previous record, in device units, with no cursor and no window edge to
 * stop it. Positive x is right, positive y is down. */
struct savanxp_gui_pointer_motion {
    int32_t dx;
    int32_t dy;
    int32_t wheel; /* as in savanxp_mouse_event.wheel */
    uint32_t buttons;
};

enum savanxp_wm_event_kind {
    SAVANXP_WM_EVENT_KEY = 1,
    SAVANXP_WM_EVENT_POINTER = 2,
    /* The first record a client reads after connecting (protocol v5): the
     * WM's answer to its hello. payload.welcome. */
    SAVANXP_WM_EVENT_WELCOME = 3,
    /* Relative motion while the pointer is captured. payload.motion. */
    SAVANXP_WM_EVENT_POINTER_MOTION = 4,
    /* A drag over the window, dropped on it, or ended (the source).
     * payload.drag. docs/desktop/DRAG_AND_DROP.md */
    SAVANXP_WM_EVENT_DRAG = 5,
    /* A setting every window draws with changed: read it again, measure
     * again and repaint. Sent to each process's main window (window_id 0)
     * once, for all its windows. payload.settings. A client that does not
     * know the kind skips the record, as any unknown one. */
    SAVANXP_WM_EVENT_SETTINGS = 6,
};

struct savanxp_wm_settings_event {
    uint32_t changed; /* SAVANXP_WM_SETTINGS_* */
};

enum savanxp_wm_drag_phase {
    SAVANXP_WM_DRAG_ENTER = 1, /* the drag came over the window */
    SAVANXP_WM_DRAG_OVER = 2,  /* the pointer moved over it */
    SAVANXP_WM_DRAG_LEAVE = 3, /* it left, was cancelled, or was let go without the window's acceptance */
    SAVANXP_WM_DRAG_DROP = 4,  /* dropped here with `effect`: read /dev/dragdata now */
    SAVANXP_WM_DRAG_END = 5,   /* to the source: over, `effect` is what the drop took, 0 for nothing */
};

struct savanxp_wm_drag_event {
    uint32_t phase;   /* enum savanxp_wm_drag_phase */
    int32_t x;        /* the window's client coordinates */
    int32_t y;
    uint32_t drag;    /* the drag's number, never 0 */
    uint32_t effects; /* what the source allows */
    uint32_t effect;  /* DROP and END: the effect taken */
};

/*
 * Connecting to the WM, protocol v5 (wm/wm_protocol.h). A client opens the
 * WM's port (SAVANXP_WM_PORT_NAME) and writes this hello on the request pipe;
 * the WM answers on the event pipe with a WELCOME record. With status 0, the
 * handles are already queued on the event pipe, in this order: the surface
 * section, the wake event, the session's submit event, then the input ring
 * (if SAVANXP_WM_HELLO_INPUT_RING was asked) or the window list section (for
 * the shell), then the request event (if SAVANXP_WM_HELLO_REQUEST_EVENT was
 * asked). 32 bytes, like an event record.
 */
#define SAVANXP_WM_HELLO_MAGIC 0x4f4c4548u /* "HELO" */
#define SAVANXP_WM_PROTOCOL_VERSION 5u

/* The client wants its input on a shared ring instead of the event pipe
 * (what a native client without a POSIX read used to need). */
#define SAVANXP_WM_HELLO_INPUT_RING 0x00000001u
/* The client asks for the shell role (wm/wm_shell_protocol.h). Granted
 * only to a process the session manager started -- its parent is the WM's
 * parent, or the WM itself -- and to one at a time; otherwise the welcome
 * carries -EACCES. See docs/desktop/DESKTOP_ARCHITECTURE.md#who-is-the-shell-
 * decided-by-parentage. */
#define SAVANXP_WM_HELLO_SHELL 0x00000002u
/* The client sets a request event of its own after a request in its header,
 * and the submit event only after a frame: frames go to compositord, requests
 * to the WM (docs/desktop/DESKTOP_ARCHITECTURE.md#frames). A client that does
 * not ask has its requests seen on the WM's next tick. */
#define SAVANXP_WM_HELLO_REQUEST_EVENT 0x00000004u
/* Not a window: the session is ending. Granted only to the WM's own parent,
 * the session manager. The WM asks every application window to close, as
 * its X does, and keeps the shell; it answers once, on the event pipe, with
 * a WELCOME record when no application window is left (status 0) or when
 * one turned the close down (-ECANCELED). Nothing else travels on that
 * connection (docs/kernel/POWER.md#ending-the-session). */
#define SAVANXP_WM_HELLO_END_SESSION 0x00000008u
/* Not a window: a copy of the task list (wm/wm_shell_protocol.h) as it is
 * now, for a program with no window of its own (`tasklist`). Any client may
 * ask. The WM answers once with a WELCOME and one handle, a section holding a
 * savanxp_wm_window_list, and the connection is over
 * (docs/desktop/WM_SUBSYSTEM.md#the-task-list-without-a-window). */
#define SAVANXP_WM_HELLO_TASK_LIST 0x00000010u

struct savanxp_wm_hello {
    uint32_t magic;        /* SAVANXP_WM_HELLO_MAGIC */
    uint32_t version;      /* SAVANXP_WM_PROTOCOL_VERSION */
    uint32_t flags;        /* SAVANXP_WM_HELLO_* */
    uint32_t launch_flags; /* SAVANXP_DESKTOP_LAUNCH_FLAG_*, what the program declares about itself */
    uint32_t reserved[4];
};

/* The welcome carries the outcome; the rest of the window (size, style) is in
 * the surface header as always. */
#define SAVANXP_WM_WELCOME_SHELL 0x00000001u /* the connection has the shell role */
#define SAVANXP_WM_WELCOME_REQUEST_EVENT 0x00000002u /* the request event is the last handle */

struct savanxp_wm_welcome {
    int32_t status;        /* 0, or -errno and no handles */
    uint32_t handle_count; /* handles queued before this record */
    uint32_t flags;        /* SAVANXP_WM_WELCOME_* */
    uint32_t reserved[3];
};

/* Record of the WM -> client event channel (wm/wm_protocol.h). Keyboard and
 * pointer share the pipe, so each record says what it carries. It is 32 bytes
 * on purpose: the kernel pipe holds 8 KiB, an exact multiple, and as long as
 * every write and read is of whole records the free space is too -- a write
 * never ends up halfway. */
struct savanxp_wm_event {
    uint32_t kind; /* enum savanxp_wm_event_kind */
    /* Ventana del proceso a la que va el evento: 0 la principal, 1..N una con
     * dueno (SAVANXP_WM_MAX_OWNED_WINDOWS). El pipe es uno por proceso. */
    uint32_t window_id;
    union {
        struct savanxp_input_event key;
        struct savanxp_gui_pointer_event pointer;
        struct savanxp_gui_pointer_motion motion;
        struct savanxp_wm_welcome welcome;
        struct savanxp_wm_drag_event drag;
        struct savanxp_wm_settings_event settings;
        uint8_t bytes[24];
    } payload;
};

/* WM -> client input ring for native processes, which cannot read the pipe
 * (wm/wm_protocol.h). The same 32-byte record, the same SPSC discipline as
 * the launch queue: the WM writes the record and THEN publishes head; the
 * client drains up to head and then publishes tail. Both counters only grow
 * (index = sequence % capacity). Full is head - tail == capacity and is
 * dropped like a full pipe: losing input from a client that does not drain is
 * better than freezing the session. */
#define SAVANXP_WM_INPUT_RING_CAPACITY 64u
#define SAVANXP_WM_INPUT_RING_MAGIC 0x574D4952u
#define SAVANXP_WM_INPUT_RING_VERSION_1 1u

struct savanxp_wm_input_ring {
    uint32_t magic;
    uint32_t version;
    uint64_t head; /* lo escribe solo el WM */
    uint64_t tail; /* lo escribe solo el cliente */
    struct savanxp_wm_event records[SAVANXP_WM_INPUT_RING_CAPACITY];
};

struct savanxp_net_info {
    uint8_t present;
    uint8_t up;
    uint8_t link;
    uint8_t reserved0;
    uint8_t mac[6];
    uint16_t reserved1;
    uint32_t ipv4;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t last_status;
    uint32_t tx_frames;
    uint32_t rx_frames;
    uint32_t tx_errors;
    uint32_t rx_errors;
    uint32_t arp_requests;
    uint32_t arp_timeouts;
    uint32_t ping_requests;
    uint32_t ping_timeouts;
};

struct savanxp_net_ping_result {
    uint32_t ipv4;
    uint32_t reply_ipv4;
    uint32_t elapsed_ms;
    uint8_t ttl;
    uint8_t reserved[3];
};

struct savanxp_net_ping_request {
    uint32_t ipv4;
    uint32_t timeout_ms;
    uint16_t sequence;
    uint16_t payload_size;
    uint64_t result_ptr;
};

/* Contadores del camino TCP. Son la prueba observable de que la retransmision
 * y el reensamblado corrieron de verdad: un stack que solo funcione contra una
 * red perfecta los deja en cero. */
struct savanxp_net_tcp_stats {
    uint32_t segments_sent;
    uint32_t segments_received;
    uint32_t retransmits;
    uint32_t rx_out_of_order;
    uint32_t rx_duplicates;
    uint32_t rx_out_of_window;
    uint32_t window_updates;
    uint32_t aborts;
};

/* Read-only lifetime diagnostics. Counts include both native and POSIX sockets;
 * detached state belongs to the protocol, not to a live application handle. */
struct savanxp_net_tcp_lifetimes {
    uint32_t attached;
    uint32_t closing;
    uint32_t time_wait;
    uint32_t fin_retransmits;
    uint32_t close_timeouts;
};

/* Fault injection on the TCP path, for the tests; setting it requires the
 * system. Every field is a period: 0 turns it off, N > 0 affects one segment
 * in N. Without this nothing exercises retransmission, because neither slirp
 * nor a lab LAN loses packets when one needs them to.
 *
 * drop_tx_every counts only the segments that consume sequence space (data,
 * SYN, FIN); reorder_rx_every and corrupt_rx_every only the ones that carry
 * data. Those exercise our retransmission, the reassembly and the checksum.
 * Counting bare ACKs too, which are most of the traffic, spends the period on
 * them. A corrupted segment has one payload byte flipped before its checksum
 * is verified. */
struct savanxp_net_tcp_fault {
    uint32_t drop_tx_every;
    uint32_t drop_rx_every;
    uint32_t reorder_rx_every;
    uint32_t corrupt_rx_every;
};

struct savanxp_pcspk_beep {
    uint32_t frequency_hz;
    uint32_t duration_ms;
};

struct savanxp_sockaddr_in {
    uint32_t ipv4;
    uint16_t port;
    uint16_t reserved0;
};

/*
 * Yield request used by the idle trampoline (kernel/process.cpp). It is still
 * delivered as a trap because the idle "process" is a real ring-3 context with
 * no other way to re-enter the scheduler. The number belongs here, not to the
 * POSIX surface: the kernel does not route it through the POSIX dispatcher.
 */
#define SAVANXP_SYS_YIELD 8

enum savanxp_open_flags {
    SAVANXP_OPEN_READ = 1u << 0,
    SAVANXP_OPEN_WRITE = 1u << 1,
    SAVANXP_OPEN_CREATE = 1u << 2,
    SAVANXP_OPEN_TRUNCATE = 1u << 3,
    SAVANXP_OPEN_APPEND = 1u << 4,
    SAVANXP_OPEN_NONBLOCK = 1u << 5,
    /* The third argument of OPEN is the mode a created file gets (permission
     * bits, the umask already applied). Without it a created file is 0644:
     * binaries built before modes existed leave that register undefined. */
    SAVANXP_OPEN_MODE = 1u << 6,
    SAVANXP_OPEN_EXCLUSIVE = 1u << 7, /* with CREATE: fail if the name exists */
};

enum savanxp_poll_events {
    SAVANXP_POLLIN = 0x0001,
    SAVANXP_POLLOUT = 0x0004,
    SAVANXP_POLLERR = 0x0008,
    SAVANXP_POLLHUP = 0x0010,
    SAVANXP_POLLNVAL = 0x0020,
};

enum savanxp_signal_number {
    SAVANXP_SIGINT = 2,
    SAVANXP_SIGKILL = 9,
    SAVANXP_SIGPIPE = 13,
    SAVANXP_SIGTERM = 15,
    SAVANXP_SIGCHLD = 17,
};

enum savanxp_socket_domain {
    SAVANXP_AF_INET = 1,
};

enum savanxp_socket_type {
    SAVANXP_SOCK_DGRAM = 1,
    SAVANXP_SOCK_STREAM = 2,
};

enum savanxp_socket_protocol {
    SAVANXP_IPPROTO_UDP = 17,
    SAVANXP_IPPROTO_TCP = 6,
};

/* Opciones de SAVANXP_SYS_SETSOCKOPT. Los valores coinciden con los SO_* de
 * <sys/socket.h> a proposito, para que la capa POSIX no tenga que traducir.
 * El plazo va en milisegundos y 0 significa esperar indefinidamente, igual que
 * en POSIX. */
enum savanxp_socket_option {
    SAVANXP_SO_RCVTIMEO = 20,
    SAVANXP_SO_SNDTIMEO = 21,
};

enum savanxp_process_state {
    SAVANXP_PROC_UNUSED = 0,
    SAVANXP_PROC_READY = 1,
    SAVANXP_PROC_RUNNING = 2,
    SAVANXP_PROC_BLOCKED_READ = 3,
    SAVANXP_PROC_BLOCKED_WRITE = 4,
    SAVANXP_PROC_BLOCKED_WAIT = 5,
    SAVANXP_PROC_SLEEPING = 6,
    SAVANXP_PROC_ZOMBIE = 7,
};
