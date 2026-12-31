#include "libc.h"
#include "savanxp/wm_shell_protocol.h"

/* The kernel generator's state through POSIX (docs/kernel/RANDOM.md): the
 * smoke machine has virtio-rng, so it must be seeded from it. */
static int random_is_seeded(void) {
    struct savanxp_random_status status = {0};
    if (random_status(&status) != 0 || status.seeded != 1 ||
        (status.sources & SAVANXP_RANDOM_SOURCE_VIRTIO_RNG) == 0) {
        puts_out("smoke: the kernel generator is not seeded from virtio-rng\n");
        return 0;
    }
    return 1;
}

/* The storage devices through POSIX (docs/userland/DISK_MANAGEMENT.md), as
 * Files lists the volumes: the root is a mounted SxFS volume with its sizes,
 * the list ends, and a bad pointer is refused. */
static int storage_lists_the_root(void) {
    struct savanxp_storage_device device;
    unsigned long index = 0;
    int root_found = 0;
    long result;

    while (index < 64ul && (result = storage_snapshot(index, &device)) == 1) {
        if ((device.flags & SAVANXP_STORAGE_MOUNTED) != 0 && strcmp(device.mount_point, "/") == 0) {
            root_found = (device.flags & SAVANXP_STORAGE_SYSTEM) != 0 &&
                (strcmp(device.fs_name, "sxfs") == 0 || strcmp(device.fs_name, "sxfs3") == 0) &&
                device.total_bytes != 0 && device.free_bytes <= device.total_bytes &&
                device.used_bytes <= device.total_bytes;
        }
        ++index;
    }
    if (result != 0 || index == 0 || index == 64ul) {
        printf("smoke: storage_snapshot listed %lu devices and ended with %ld\n", index, result);
        return 0;
    }
    if (!root_found) {
        puts_out("smoke: storage_snapshot has no mounted SxFS system volume at /\n");
        return 0;
    }
    if (storage_snapshot(0, (struct savanxp_storage_device*)16) != -SAVANXP_EINVAL) {
        puts_out("smoke: storage_snapshot took a bad pointer\n");
        return 0;
    }
    printf("smoke: ok storage_snapshot devices=%lu\n", index);
    return 1;
}

/* The hardware inventory through POSIX (docs/kernel/DEVICE_INVENTORY.md),
 * SUN's DEVICE_SNAPSHOT: the computer first, every parent before its
 * children, one generation, and the smoke machine's virtio-rng started with
 * the memory range its driver claimed and held by the entropy source (a
 * class session). */
static int devices_list_the_machine(void) {
    static struct savanxp_device_info devices[256];
    long count = device_snapshot(devices, 256);
    long index;
    long other;
    int rng_started = 0;

    if (count < 2 || count > 256 || devices[0].bus != SAVANXP_DEVICE_BUS_ROOT) {
        printf("smoke: device_snapshot returned %ld\n", count);
        return 0;
    }
    for (index = 1; index < count; ++index) {
        int parent_before = 0;
        for (other = 0; other < index; ++other) {
            if (devices[other].id == devices[index].parent_id) {
                parent_before = 1;
            }
        }
        if (!parent_before || devices[index].generation != devices[0].generation) {
            printf("smoke: device_snapshot record %ld is out of order\n", index);
            return 0;
        }
        if (strcmp(devices[index].driver, "virtio-rng") == 0 && devices[index].state == SAVANXP_DEVICE_STARTED &&
            devices[index].sessions != 0u) {
            unsigned int resource;
            for (resource = 0; resource < devices[index].resource_count &&
                 resource < SAVANXP_DEVICE_MAX_RESOURCES; ++resource) {
                const struct savanxp_device_resource* range = &devices[index].resources[resource];
                if (range->kind == SAVANXP_DEVICE_RESOURCE_MEMORY &&
                    (range->flags & SAVANXP_DEVICE_RESOURCE_CLAIMED) != 0u && range->length != 0u) {
                    rng_started = 1;
                }
            }
        }
    }
    if (!rng_started) {
        puts_out("smoke: device_snapshot has no started, held virtio-rng with a claimed range\n");
        return 0;
    }
    if (device_snapshot((struct savanxp_device_info*)16, 1) != -SAVANXP_EINVAL) {
        puts_out("smoke: device_snapshot took a bad pointer\n");
        return 0;
    }
    printf("smoke: ok device_snapshot devices=%ld\n", count);
    return 1;
}

/* Verifies that repeated anonymous sections, file opens, and forked child
 * processes leaving mappings open reclaim pages, sections, and process slots
 * without leaking. */
static int validate_resource_reclamation(void) {
    static const unsigned long kParentBytes = 2u * 1024u * 1024u;
    static const unsigned long kChildBytes = 1u * 1024u * 1024u;
    static const uint64_t kMemSlackBytes = 256u * 1024u;
    static const int kRounds = 8;
    struct savanxp_system_info before;
    struct savanxp_system_info after;
    int round;

    /* Warm up once before capturing the baseline. */
    {
        long sec = section_create(kChildBytes, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
        if (sec >= 0) {
            volatile unsigned char* view =
                (volatile unsigned char*)map_view((int)sec, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
            if (view != 0) {
                for (unsigned long off = 0; off < kChildBytes; off += 4096u) {
                    view[off] = 0x5au;
                }
                (void)unmap_view((void*)view);
            }
            (void)savanxp_close((int)sec);
        }
        long pid = savanxp_fork();
        if (pid == 0) {
            long csec = section_create(kChildBytes, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
            if (csec >= 0) {
                volatile unsigned char* cview =
                    (volatile unsigned char*)map_view((int)csec, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
                if (cview != 0) {
                    for (unsigned long off = 0; off < kChildBytes; off += 4096u) {
                        cview[off] = 0xa5u;
                    }
                }
            }
            exit(0);
        }
        if (pid > 0) {
            int status = -1;
            (void)savanxp_waitpid((int)pid, &status);
        }
    }

    if (system_info(&before) != 0) {
        puts_out("SMOKE FAIL system_info before reclamation check\n");
        return 0;
    }

    for (round = 0; round < kRounds; ++round) {
        long sec = section_create(kParentBytes, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
        volatile unsigned char* view;
        long pid;
        int status = -1;
        if (sec < 0) {
            printf("SMOKE FAIL section_create round=%d\n", round);
            return 0;
        }
        view = (volatile unsigned char*)map_view((int)sec, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
        if (view == 0 || (long)view < 0) {
            (void)savanxp_close((int)sec);
            printf("SMOKE FAIL map_view round=%d\n", round);
            return 0;
        }
        for (unsigned long off = 0; off < kParentBytes; off += 4096u) {
            view[off] = (unsigned char)(round + 1);
        }
        if (unmap_view((void*)view) != 0 || savanxp_close((int)sec) != 0) {
            printf("SMOKE FAIL unmap/close round=%d\n", round);
            return 0;
        }

        pid = savanxp_fork();
        if (pid < 0) {
            printf("SMOKE FAIL fork round=%d\n", round);
            return 0;
        }
        if (pid == 0) {
            /* Deliberately exit without unmapping/closing so exit teardown reclaims. */
            long csec = section_create(kChildBytes, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
            if (csec < 0) exit(1);
            volatile unsigned char* cview =
                (volatile unsigned char*)map_view((int)csec, SAVANXP_SECTION_READ | SAVANXP_SECTION_WRITE);
            if (cview == 0 || (long)cview < 0) exit(2);
            for (unsigned long off = 0; off < kChildBytes; off += 4096u) {
                cview[off] = (unsigned char)(0x80 + round);
            }
            exit(0);
        }
        if (savanxp_waitpid((int)pid, &status) < 0 || status != 0) {
            printf("SMOKE FAIL reclaim child status=%d round=%d\n", status, round);
            return 0;
        }
    }

    if (system_info(&after) != 0) {
        puts_out("SMOKE FAIL system_info after reclamation check\n");
        return 0;
    }

    printf("smoke: reclaim mem_before=%llu mem_after=%llu sections=%u->%u file_sections=%u->%u procs=%u->%u\n",
           (unsigned long long)before.memory_free_bytes,
           (unsigned long long)after.memory_free_bytes,
           before.sections_live, after.sections_live,
           before.file_sections_live, after.file_sections_live,
           before.process_count, after.process_count);

    if (after.sections_live != before.sections_live ||
        after.file_sections_live != before.file_sections_live ||
        after.process_count != before.process_count ||
        after.memory_free_bytes + kMemSlackBytes < before.memory_free_bytes) {
        puts_out("SMOKE FAIL resource reclamation leak detected\n");
        return 0;
    }
    puts_out("smoke: ok resource_reclamation\n");
    return 1;
}

static int run_and_expect(const char* path, const char* const* argv, int argc, int expected_status) {
    int status = -1;
    long pid = spawn(path, argv, argc);
    if (pid < 0) {
        printf("SMOKE FAIL spawn %s (%s)\n", path, result_error_string(pid));
        return 0;
    }
    if (savanxp_waitpid((int)pid, &status) < 0) {
        printf("SMOKE FAIL waitpid %s\n", path);
        return 0;
    }
    if (status != expected_status) {
        printf("SMOKE FAIL status %s expected=%d got=%d\n", path, expected_status, status);
        return 0;
    }
    printf("smoke: ok %s\n", path);
    return 1;
}

/* Runs a program with its standard output in a file, for the checks that
 * have to read what it printed. */
static int run_to_file(const char* path, const char* const* argv, int argc, const char* output_path) {
    int status = -1;
    long fd = savanxp_open_mode(output_path, SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE | SAVANXP_OPEN_TRUNCATE);
    long pid;
    if (fd < 0) {
        printf("SMOKE FAIL open %s\n", output_path);
        return 0;
    }
    pid = spawn_fds(path, argv, argc, 0, (int)fd, 2);
    savanxp_close((int)fd);
    if (pid < 0 || savanxp_waitpid((int)pid, &status) < 0 || status != 0) {
        printf("SMOKE FAIL run %s > %s\n", path, output_path);
        return 0;
    }
    printf("smoke: ok %s > %s\n", path, output_path);
    return 1;
}

static int file_exists(const char* path) {
    long fd = savanxp_open(path);
    if (fd < 0) {
        return 0;
    }
    savanxp_close((int)fd);
    return 1;
}

static int text_contains(const char* text, const char* needle) {
    size_t needle_length = strlen(needle);
    if (needle_length == 0) {
        return 1;
    }
    for (size_t index = 0; text[index] != '\0'; ++index) {
        if (strncmp(text + index, needle, needle_length) == 0) {
            return 1;
        }
    }
    return 0;
}

static int validate_file_contains(const char* path, const char* needle) {
    char buffer[256] = {};
    savanxp_sync();
    long fd = savanxp_open(path);
    if (fd < 0) {
        printf("SMOKE FAIL missing %s\n", path);
        return 0;
    }
    if (savanxp_read((int)fd, buffer, sizeof(buffer) - 1) <= 0) {
        savanxp_close((int)fd);
        printf("SMOKE FAIL unable to read %s\n", path);
        return 0;
    }
    savanxp_close((int)fd);
    if (!text_contains(buffer, needle)) {
        printf("SMOKE FAIL %s missing content '%s'\n", path, needle);
        return 0;
    }
    printf("smoke: validated %s\n", path);
    return 1;
}

/* The boot volume (FAT): the development boot drive mounted at /boot. Its
 * limine.conf reads back and the kernel it booted starts with the ELF magic.
 * The system writes there too: a directory, a file written, renamed, read
 * back and removed. The drive sits under a QEMU snapshot overlay
 * (tools/run_qemu.py), so none of this reaches build/image. */
static int validate_boot_volume(void) {
    static const char text[] = "fat-write";
    char magic[4] = {};
    char back[sizeof(text)] = {};
    long fd;

    if (!validate_file_contains("/boot/limine.conf", "default_entry")) {
        return 0;
    }
    fd = savanxp_open("/boot/boot/kernel.elf");
    if (fd < 0 || savanxp_read((int)fd, magic, sizeof(magic)) != (long)sizeof(magic) ||
        magic[0] != 0x7f || magic[1] != 'E' || magic[2] != 'L' || magic[3] != 'F') {
        if (fd >= 0) {
            savanxp_close((int)fd);
        }
        puts_out("SMOKE FAIL /boot/boot/kernel.elf does not read as ELF\n");
        return 0;
    }
    savanxp_close((int)fd);

    (void)savanxp_unlink("/boot/smoke/renamed.txt");
    (void)savanxp_unlink("/boot/smoke/written.txt");
    (void)savanxp_rmdir("/boot/smoke");
    if (savanxp_mkdir("/boot/smoke") < 0) {
        puts_out("SMOKE FAIL mkdir /boot/smoke\n");
        return 0;
    }
    fd = savanxp_open_mode("/boot/smoke/written.txt", SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE | SAVANXP_OPEN_TRUNCATE);
    if (fd < 0 || savanxp_write((int)fd, text, sizeof(text) - 1) != (long)(sizeof(text) - 1)) {
        if (fd >= 0) {
            savanxp_close((int)fd);
        }
        puts_out("SMOKE FAIL write /boot/smoke/written.txt\n");
        return 0;
    }
    savanxp_close((int)fd);
    if (savanxp_rename("/boot/smoke/written.txt", "/boot/smoke/renamed.txt") < 0 ||
        !file_exists("/boot/smoke/renamed.txt") || file_exists("/boot/smoke/written.txt")) {
        puts_out("SMOKE FAIL rename on /boot\n");
        return 0;
    }
    fd = savanxp_open("/boot/smoke/renamed.txt");
    if (fd < 0 || savanxp_read((int)fd, back, sizeof(back) - 1) != (long)(sizeof(text) - 1) ||
        strncmp(back, text, sizeof(text) - 1) != 0) {
        if (fd >= 0) {
            savanxp_close((int)fd);
        }
        puts_out("SMOKE FAIL /boot/smoke/renamed.txt does not read back\n");
        return 0;
    }
    savanxp_close((int)fd);
    if (savanxp_unlink("/boot/smoke/renamed.txt") < 0 || savanxp_rmdir("/boot/smoke") < 0 ||
        file_exists("/boot/smoke")) {
        puts_out("SMOKE FAIL cleaning /boot/smoke\n");
        return 0;
    }
    printf("smoke: validated /boot (FAT read and write)\n");
    return 1;
}

/* A command line longer than sh takes (255 characters): the redirection at
 * its head would run if sh ran the line cut short, as it used to. */
static const char* overlong_line(void) {
    static char line[320];
    const char* head = "echo cut > /smoke/longline.txt";
    size_t length = strlen(head);

    memcpy(line, head, length);
    while (length < sizeof(line) - 6) {
        line[length++] = ' ';
    }
    memcpy(line + length, "tail", 5);
    return line;
}

/* gfx_task_list_snapshot, the task list for a program with no window: no
 * buffer is EINVAL, and the call reaches the WM or says there is none. The
 * list itself is checked against a real window in session-end-smoke. */
static int validate_task_list_snapshot(void) {
    static struct savanxp_wm_window_list list;
    long result;

    if (gfx_task_list_snapshot(0) != -SAVANXP_EINVAL) {
        printf("SMOKE FAIL gfx_task_list_snapshot accepted no buffer\n");
        return 0;
    }
    result = gfx_task_list_snapshot(&list);
    if (result == -SAVANXP_ENODEV) {
        printf("smoke: ok gfx_task_list_snapshot (no desktop)\n");
        return 1;
    }
    if (result != 0 || list.version != SAVANXP_WM_SHELL_PROTOCOL_VERSION || list.count > SAVANXP_WM_MAX_WINDOWS) {
        printf("SMOKE FAIL gfx_task_list_snapshot (%ld)\n", result);
        return 0;
    }
    printf("smoke: ok gfx_task_list_snapshot (%u windows)\n", (unsigned)list.count);
    return 1;
}

static int file_missing(const char* path) {
    return !file_exists(path);
}

static int prepare_smoke_directory(void) {
    long existing = savanxp_open("/smoke");
    const char* mkdir_argv[] = {"/bin/mkdir", "/smoke", 0};
    if (existing >= 0) {
        savanxp_close((int)existing);
        (void)savanxp_unlink("/smoke/sh.txt");
        (void)savanxp_unlink("/smoke/readme.copy");
        (void)savanxp_unlink("/smoke/readme.moved");
        printf("smoke: reusing /smoke\n");
        return 1;
    }
    if (!run_and_expect("/bin/mkdir", mkdir_argv, 2, 0)) {
        puts_out("SMOKE FAIL mkdir /smoke\n");
        return 0;
    }
    printf("smoke: prepared /smoke\n");
    return 1;
}

/* The file contract on the system volume (docs/kernel/FILESYSTEMS.md): the
 * durable-update protocol (write a temporary, fsync it, rename it over the
 * old file, fsync the directory), and a file unlinked while open, which keeps
 * its contents for the handle that has it and leaves no name behind. */
static int validate_file_contract(void) {
    static const char old_text[] = "contract-old";
    static const char new_text[] = "contract-new-version";
    char back[sizeof(new_text)] = {};
    long fd;
    long dir;
    long held;

    (void)savanxp_unlink("/smoke/contract.txt");
    (void)savanxp_unlink("/smoke/contract.tmp");
    fd = savanxp_open_mode("/smoke/contract.txt", SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE | SAVANXP_OPEN_TRUNCATE);
    if (fd < 0 || savanxp_write((int)fd, old_text, sizeof(old_text) - 1) != (long)(sizeof(old_text) - 1) ||
        savanxp_fsync((int)fd) < 0) {
        puts_out("SMOKE FAIL write and fsync /smoke/contract.txt\n");
        return 0;
    }
    savanxp_close((int)fd);

    /* The reader that had the old file open keeps the old bytes. */
    held = savanxp_open("/smoke/contract.txt");
    fd = savanxp_open_mode("/smoke/contract.tmp", SAVANXP_OPEN_WRITE | SAVANXP_OPEN_CREATE | SAVANXP_OPEN_TRUNCATE);
    if (held < 0 || fd < 0 ||
        savanxp_write((int)fd, new_text, sizeof(new_text) - 1) != (long)(sizeof(new_text) - 1) ||
        savanxp_fsync((int)fd) < 0) {
        puts_out("SMOKE FAIL write and fsync /smoke/contract.tmp\n");
        return 0;
    }
    savanxp_close((int)fd);
    if (savanxp_rename_noreplace("/smoke/contract.tmp", "/smoke/contract.txt") != -SAVANXP_EEXIST ||
        !validate_file_contains("/smoke/contract.txt", old_text) ||
        !validate_file_contains("/smoke/contract.tmp", new_text)) {
        puts_out("SMOKE FAIL rename without replacement\n");
        return 0;
    }
    dir = savanxp_open("/smoke");
    if (savanxp_rename("/smoke/contract.tmp", "/smoke/contract.txt") < 0 ||
        dir < 0 || savanxp_fsync((int)dir) < 0 || file_exists("/smoke/contract.tmp")) {
        puts_out("SMOKE FAIL rename over /smoke/contract.txt\n");
        return 0;
    }
    savanxp_close((int)dir);
    if (!validate_file_contains("/smoke/contract.txt", new_text)) {
        return 0;
    }
    if (savanxp_read((int)held, back, sizeof(back) - 1) != (long)(sizeof(old_text) - 1) ||
        strncmp(back, old_text, sizeof(old_text) - 1) != 0) {
        puts_out("SMOKE FAIL the replaced file changed under its open handle\n");
        return 0;
    }
    savanxp_close((int)held);

    held = savanxp_open("/smoke/contract.txt");
    memset(back, 0, sizeof(back));
    if (held < 0 || savanxp_unlink("/smoke/contract.txt") < 0 || file_exists("/smoke/contract.txt") ||
        savanxp_read((int)held, back, sizeof(back) - 1) != (long)(sizeof(new_text) - 1) ||
        strncmp(back, new_text, sizeof(new_text) - 1) != 0) {
        puts_out("SMOKE FAIL unlink of an open file\n");
        return 0;
    }
    savanxp_close((int)held);
    if (savanxp_fsync(1000) >= 0) {
        puts_out("SMOKE FAIL fsync accepted a bad descriptor\n");
        return 0;
    }
    printf("smoke: validated the file contract (fsync, rename over, unlink while open)\n");
    return 1;
}

static void cleanup_smoke_directory(void) {
    (void)savanxp_unlink("/smoke/contract.txt");
    (void)savanxp_unlink("/smoke/contract.tmp");
    (void)savanxp_unlink("/smoke/sh.txt");
    (void)savanxp_unlink("/smoke/which.txt");
    (void)savanxp_unlink("/smoke/readme.copy");
    (void)savanxp_unlink("/smoke/readme.moved");
    (void)savanxp_rmdir("/smoke");
}

int main(void) {
    const char* forktest_argv[] = {"/bin/forktest", 0};
    const char* vforktest_argv[] = {"/bin/vforktest", 0};
    const char* cwdtest_argv[] = {"/bin/cwdtest", 0};
    const char* idtest_argv[] = {"/bin/idtest", 0};
    const char* smptest_argv[] = {"/bin/smptest", 0};
    const char* polltest_argv[] = {"/bin/polltest", 0};
    const char* sigtest_argv[] = {"/bin/sigtest", 0};
    const char* eventtest_argv[] = {"/bin/eventtest", 0};
    const char* timertest_argv[] = {"/bin/timertest", 0};
    const char* sectiontest_argv[] = {"/bin/sectiontest", 0};
    const char* ldtest_argv[] = {"/bin/ldtest", 0};
    const char* libtest_argv[] = {"/bin/libtest", 0};
    const char* interptest_argv[] = {"/bin/interptest", 0};
    const char* brokentest_argv[] = {"/bin/brokentest", 0};
    const char* missingtest_argv[] = {"/bin/missingtest", 0};
    const char* diamondtest_argv[] = {"/bin/diamondtest", 0};
    const char* dltest_argv[] = {"/bin/dltest", 0};
    const char* slottest_argv[] = {"/bin/slottest", 0};
    const char* needstest_argv[] = {"/bin/needstest", 0};
    const char* pietest_argv[] = {"/bin/pietest", 0};
    const char* handletest_argv[] = {"/bin/handletest", 0};
    const char* semaphoretest_argv[] = {"/bin/semaphoretest", 0};
    const char* cliptest_argv[] = {"/bin/cliptest", 0};
    const char* seltest_argv[] = {"/bin/seltest", 0};
    const char* guicliptest_argv[] = {"/system/guicliptest.sxe", 0};
    const char* mmaptest_argv[] = {"/bin/mmaptest", 0};
    const char* locktest_argv[] = {"/bin/locktest", 0};
    const char* heaptest_argv[] = {"/bin/heaptest", 0};
    const char* sh_argv[] = {"/bin/sh", "-c", "echo shell-redirect > /smoke/sh.txt", 0};
    const char* long_argv[] = {"/bin/sh", "-c", overlong_line(), 0};
    /* A SUN program is console.sxe on disk; the shell finds it as `console`. */
    const char* which_argv[] = {"/bin/sh", "-c", "which console", 0};
    const char* echo_argv[] = {"/bin/echo", "smoke-echo", 0};
    const char* cat_argv[] = {"/bin/cat", "/smoke/sh.txt", 0};
    const char* ls_argv[] = {"/bin/ls", "/bin", 0};
    const char* cp_alias_argv[] = {"/bin/cp", "/smoke/readme.copy", "/disk/smoke/./readme.copy", 0};
    const char* cp_argv[] = {"/bin/cp", "/README", "/smoke/readme.copy", 0};
    const char* mv_argv[] = {"/bin/mv", "/smoke/readme.copy", "/smoke/readme.moved", 0};
    const char* rm_argv[] = {"/bin/rm", "/smoke/readme.moved", 0};
    const char* ps_argv[] = {"/bin/ps", 0};
    /* The recursive forms: a tree made with mkdir -p, copied with cp -r and
     * removed with rm -r, both copies. Several entries per directory: rm -r
     * deletes each right after reading it, which an index-based listing
     * would answer by skipping every other one (VFS-C slice 5a). */
    const char* mkdir_tree_argv[] = {"/bin/mkdir", "-p", "/smoke/tree/sub", 0};
    const char* cp_into_tree_argv[] = {"/bin/cp", "/README", "/smoke/tree/sub", 0};
    const char* cp_second_argv[] = {"/bin/cp", "/README", "/smoke/tree/sub/second", 0};
    const char* cp_third_argv[] = {"/bin/cp", "/README", "/smoke/tree/sub/third", 0};
    const char* cp_beside_sub_argv[] = {"/bin/cp", "/README", "/smoke/tree/beside", 0};
    const char* cp_tree_argv[] = {"/bin/cp", "-r", "/smoke/tree", "/smoke/tree2", 0};
    const char* rm_tree_argv[] = {"/bin/rm", "-r", "/smoke/tree", "/smoke/tree2", 0};
    const char* libctest_argv[] = {"/bin/libctest", 0};
    const char* stacktest_argv[] = {"/bin/stacktest", 0};
    /* The two image backends have different readers in the kernel:
     * /rescue/bin comes from the initramfs (in memory) and /bin from the SxFS
     * vnode, which is the path that stopped copying the whole image. */
    const char* imagetest_argv[] = {"/rescue/bin/imagetest", 0};
    const char* imagetest_disk_argv[] = {"/bin/imagetest", 0};
    const char* gputest_argv[] = {"/bin/gputest", "--smoke", 0};
    const char* audiotest_argv[] = {"/bin/audiotest", "--smoke", 0};
    /* El informe de consistencia tiene que dar "clean" sobre el volumen que el
     * propio smoke acaba de usar para escribir y borrar. Es la unica forma de
     * comprobar que la reconciliacion no inventa fugas donde no las hay: si
     * create/write/rm/update dejan el bitmap y los extents fuera de sincronia,
     * aqui se ve. */
    const char* fscheck_argv[] = {"/bin/fscheck", 0};
    const char* fdtest_argv[] = {"/bin/fdtest", 0};

    puts_out("SMOKE START\n");

    if (!file_exists("/bin/forktest") ||
        !file_exists("/bin/fdtest") ||
        !file_exists("/bin/vforktest") ||
        !file_exists("/bin/smptest") ||
        !file_exists("/bin/polltest") ||
        !file_exists("/bin/sigtest") ||
        !file_exists("/bin/eventtest") ||
        !file_exists("/bin/timertest") ||
        !file_exists("/bin/sectiontest") ||
        !file_exists("/bin/ldtest") ||
        !file_exists("/bin/brokentest") ||
        !file_exists("/bin/missingtest") ||
        !file_exists("/bin/diamondtest") ||
        !file_exists("/bin/dltest") ||
        !file_exists("/lib/libdlmod_two.so.0.4") ||
        !file_exists("/bin/slottest") ||
        !file_exists("/bin/needstest") ||
        !file_exists("/lib/libdia_top.so.0.4") ||
        !file_exists("/lib/libbroken.so.0.4") ||
        !file_exists("/bin/libtest") ||
        !file_exists("/bin/interptest") ||
        !file_exists("/bin/pietest") ||
        !file_exists("/bin/handletest") ||
        !file_exists("/bin/semaphoretest") ||
        !file_exists("/bin/cliptest") ||
        !file_exists("/bin/seltest") ||
        !file_exists("/system/guicliptest.sxe") ||
        !file_exists("/bin/mmaptest") ||
        !file_exists("/bin/locktest") ||
        !file_exists("/bin/heaptest") ||
        !file_exists("/bin/idtest") ||
        !file_exists("/bin/sh") ||
        !file_exists("/bin/ls") ||
        !file_exists("/bin/cat") ||
        !file_exists("/bin/echo") ||
        !file_exists("/bin/mkdir") ||
        !file_exists("/bin/rm") ||
        !file_exists("/bin/mv") ||
        !file_exists("/bin/cp") ||
        !file_exists("/bin/ps") ||
        !file_exists("/bin/gputest") ||
        !file_exists("/bin/audiotest")) {
        puts_out("SMOKE FAIL missing binaries in /bin\n");
        return 1;
    }

    if (!run_and_expect("/bin/forktest", forktest_argv, 1, 0) ||
        !run_and_expect("/bin/fdtest", fdtest_argv, 1, 0) ||
        /* vfork lends the space; with threads it copies (USER_ADDRESS_SPACE.md). */
        !run_and_expect("/bin/vforktest", vforktest_argv, 1, 0) ||
        /* cwd, herencia por fork y conservacion por exec (isolation slice B). */
        !run_and_expect("/bin/cwdtest", cwdtest_argv, 1, 0) ||
        /* Identities and the VFS permission check (USERS_AND_PERMISSIONS.md, phase 2). */
        !run_and_expect("/bin/idtest", idtest_argv, 1, 0) ||
        !run_and_expect("/bin/smptest", smptest_argv, 1, 0) ||
        !run_and_expect("/bin/polltest", polltest_argv, 1, 0) ||
        !run_and_expect("/bin/sigtest", sigtest_argv, 1, 0) ||
        !run_and_expect("/bin/eventtest", eventtest_argv, 1, 0) ||
        !run_and_expect("/bin/timertest", timertest_argv, 1, 0) ||
        !run_and_expect("/bin/sectiontest", sectiontest_argv, 1, 0) ||
        !run_and_expect("/bin/ldtest", ldtest_argv, 1, 0) ||
        !run_and_expect("/bin/libtest", libtest_argv, 1, 0) ||
        !run_and_expect("/bin/interptest", interptest_argv, 1, 0) ||
        /* El diagnostico del enlazador. Que la carga falle ya lo hacia; que el
         * mensaje diga el simbolo es lo que se comprueba. */
        !run_and_expect("/bin/brokentest", brokentest_argv, 1, 0) ||
        /* Los otros tres fallos que el enlazador tiene que saber explicar:
         * un archivo que no esta, una dependencia compartida que se trae dos
         * veces, y el limite de librerias. */
        !run_and_expect("/bin/missingtest", missingtest_argv, 1, 0) ||
        !run_and_expect("/bin/diamondtest", diamondtest_argv, 1, 0) ||
        /* dlopen: per-handle scopes, dladdr, and the rollback of a failed load. */
        !run_and_expect("/bin/dltest", dltest_argv, 1, 0) ||
        !run_and_expect("/bin/slottest", slottest_argv, 1, 0) ||
        /* Con la libreria en su sitio: resuelve y finds todo. */
        !run_and_expect("/bin/needstest", needstest_argv, 1, 0) ||
        !run_and_expect("/bin/pietest", pietest_argv, 1, 0) ||
        !run_and_expect("/bin/handletest", handletest_argv, 1, 0) ||
        !run_and_expect("/bin/semaphoretest", semaphoretest_argv, 1, 0) ||
        !run_and_expect("/bin/cliptest", cliptest_argv, 1, 0) ||
        !run_and_expect("/bin/seltest", seltest_argv, 1, 0) ||
        !run_and_expect("/system/guicliptest.sxe", guicliptest_argv, 1, 0) ||
        !run_and_expect("/bin/mmaptest", mmaptest_argv, 1, 0) ||
        /* fcntl record locks (docs/kernel/FILE_LOCKS.md). */
        !run_and_expect("/bin/locktest", locktest_argv, 1, 0) ||
        !run_and_expect("/bin/heaptest", heaptest_argv, 1, 0) ||
        !validate_boot_volume() ||
        !prepare_smoke_directory() ||
        !validate_file_contract() ||
        !run_and_expect("/bin/sh", sh_argv, 3, 0) ||
        !run_and_expect("/bin/sh", long_argv, 3, 1) ||
        !validate_task_list_snapshot() ||
        !file_missing("/smoke/longline.txt") ||
        !validate_file_contains("/smoke/sh.txt", "shell-redirect") ||
        !run_to_file("/bin/sh", which_argv, 3, "/smoke/which.txt") ||
        !validate_file_contains("/smoke/which.txt", "/system/console.sxe") ||
        !run_and_expect("/bin/echo", echo_argv, 2, 0) ||
        !run_and_expect("/bin/cat", cat_argv, 2, 0) ||
        !run_and_expect("/bin/ls", ls_argv, 2, 0) ||
        !run_and_expect("/bin/cp", cp_argv, 3, 0) ||
        !run_and_expect("/bin/cp", cp_alias_argv, 3, 1) ||
        !validate_file_contains("/smoke/readme.copy", "SavanXP") ||
        !run_and_expect("/bin/mv", mv_argv, 3, 0) ||
        !file_exists("/smoke/readme.moved") ||
        !run_and_expect("/bin/rm", rm_argv, 2, 0) ||
        !file_missing("/smoke/readme.moved") ||
        !run_and_expect("/bin/mkdir", mkdir_tree_argv, 3, 0) ||
        !run_and_expect("/bin/cp", cp_into_tree_argv, 3, 0) ||
        !run_and_expect("/bin/cp", cp_second_argv, 3, 0) ||
        !run_and_expect("/bin/cp", cp_third_argv, 3, 0) ||
        !run_and_expect("/bin/cp", cp_beside_sub_argv, 3, 0) ||
        !run_and_expect("/bin/cp", cp_tree_argv, 4, 0) ||
        !validate_file_contains("/smoke/tree2/sub/README", "SavanXP") ||
        !run_and_expect("/bin/rm", rm_tree_argv, 4, 0) ||
        !file_missing("/smoke/tree") ||
        !file_missing("/smoke/tree2") ||
        !run_and_expect("/bin/ps", ps_argv, 1, 0) ||
        !run_and_expect("/bin/libctest", libctest_argv, 1, 0) ||
        !random_is_seeded() ||
        !storage_lists_the_root() ||
        !devices_list_the_machine() ||
        !run_and_expect("/bin/stacktest", stacktest_argv, 1, 0) ||
        !run_and_expect("/rescue/bin/imagetest", imagetest_argv, 1, 0) ||
        !run_and_expect("/bin/imagetest", imagetest_disk_argv, 1, 0) ||
        !run_and_expect("/bin/gputest", gputest_argv, 2, 0) ||
        !run_and_expect("/bin/audiotest", audiotest_argv, 2, 0) ||
        !validate_resource_reclamation() ||
        !run_and_expect("/bin/fscheck", fscheck_argv, 0, 0)) {
        puts_out("SMOKE FAIL\n");
        return 1;
    }

    cleanup_smoke_directory();
    savanxp_sync();
    sleep_ms(250);
    puts_out("SMOKE PASS\n");
    return 0;
}
