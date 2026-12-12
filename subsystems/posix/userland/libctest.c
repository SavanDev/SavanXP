/* Test de la superficie de libc que consume codigo de terceros.
 *
 * A proposito incluye SOLO headers estandar: ni savanxp/libc.h ni "libc.h".
 * Un port (FFmpeg, ccleste, lo que venga) no conoce otra cosa, y hasta que los
 * headers dejaron de renombrar con #define esto no se podia ni escribir:
 *   - un campo de struct llamado `close` o `read` se convertia en `sx_close` /
 *     `sx_read` en las unidades que incluian <unistd.h> y quedaba con el nombre
 *     original en las que no;
 *   - los simbolos estandar (malloc, qsort, snprintf, stat, ...) directamente
 *     no existian en el link: solo estaban los sx_*.
 *
 * Por eso el test mezcla las dos cosas: nombres estandar usados como campos y
 * como funciones, y las convenciones POSIX de retorno (-1 y errno, no -errno).
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define LIBCTEST_PATH "/tmp/libctest.txt"

static int g_failures = 0;

static void check(int condition, const char* what) {
    if (!condition) {
        printf("libctest: FALLO %s\n", what);
        g_failures += 1;
    }
}

/* Campos con nombres de funciones de libc: el caso que rompia con los macros. */
struct file_ops {
    int (*close)(int fd);
    ssize_t (*read)(int fd, void* buffer, size_t count);
    ssize_t (*write)(int fd, const void* buffer, size_t count);
    const char* remove;
};

static int compare_ints(const void* left, const void* right) {
    const int a = *(const int*)left;
    const int b = *(const int*)right;
    return a < b ? -1 : (a > b ? 1 : 0);
}

static void test_string_and_memory(void) {
    char buffer[64];
    char* copy = 0;
    void* block = 0;

    check(strlen("savanxp") == 7, "strlen");
    check(strcmp("a", "a") == 0 && strcmp("a", "b") < 0, "strcmp");
    check(strncmp("abcd", "abce", 3) == 0, "strncmp");
    check(strchr("a/b", '/') != 0, "strchr");
    check(strstr("hola mundo", "mundo") != 0, "strstr");

    memset(buffer, 'x', sizeof(buffer));
    check(buffer[0] == 'x' && buffer[63] == 'x', "memset");
    memcpy(buffer, "hola", 5);
    check(strcmp(buffer, "hola") == 0, "memcpy");
    memmove(buffer + 1, buffer, 5);
    check(strcmp(buffer + 1, "hola") == 0, "memmove");
    check(memcmp("abc", "abc", 3) == 0, "memcmp");

    copy = strdup("duplicado");
    check(copy != 0 && strcmp(copy, "duplicado") == 0, "strdup");
    free(copy);

    block = malloc(4096);
    check(block != 0, "malloc");
    block = realloc(block, 8192);
    check(block != 0, "realloc");
    memset(block, 0, 8192);
    free(block);

    block = calloc(32, 16);
    check(block != 0 && ((const unsigned char*)block)[511] == 0, "calloc");
    free(block);
}

static void test_format(void) {
    char buffer[96];
    int written = snprintf(buffer, sizeof(buffer), "%s|%d|%u|%x|%c|%ld|%05d|%-4s|",
                           "s", -7, 7u, 255u, 'z', 123456789L, 42, "pad");
    check(written > 0, "snprintf devuelve el largo");
    check(strcmp(buffer, "s|-7|7|ff|z|123456789|00042|pad |") == 0, "snprintf formatea");
    if (strcmp(buffer, "s|-7|7|ff|z|123456789|00042|pad |") != 0) {
        printf("libctest:   obtuvo '%s'\n", buffer);
    }
}

static void test_sorting(void) {
    int values[] = {5, 2, 9, 1, 7};
    const int needle = 7;
    const int* found = 0;

    qsort(values, 5, sizeof(values[0]), compare_ints);
    check(values[0] == 1 && values[4] == 9, "qsort");
    found = (const int*)bsearch(&needle, values, 5, sizeof(values[0]), compare_ints);
    check(found != 0 && *found == 7, "bsearch");
}

static void test_files(const struct file_ops* ops) {
    struct stat info;
    char buffer[32] = {0};
    int fd = open(LIBCTEST_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    check(fd >= 0, "open O_CREAT");
    if (fd < 0) {
        return;
    }
    check(ops->write(fd, "contenido", 9) == 9, "write");
    check(ops->close(fd) == 0, "close devuelve 0");

    check(stat(LIBCTEST_PATH, &info) == 0, "stat");
    check(info.st_size == 9, "stat st_size");

    fd = open(LIBCTEST_PATH, O_RDONLY);
    check(fd >= 0, "open O_RDONLY");
    if (fd >= 0) {
        check(ops->read(fd, buffer, sizeof(buffer) - 1) == 9, "read");
        check(strcmp(buffer, "contenido") == 0, "read contenido");
        check(lseek(fd, 4, SEEK_SET) == 4, "lseek");
        check(fstat(fd, &info) == 0 && info.st_size == 9, "fstat");
        /* 64-bit offsets: past INT32_MAX lseek comes back whole, up to what
         * the volume stores (SxFS v2: 4 GiB - 1; v3: 16 TiB), and EINVAL past
         * it. The refused seek is past both, so it holds on either root. */
        check(sizeof(info.st_size) == 8 && sizeof(off_t) == 8, "64-bit st_size and off_t");
        check(lseek(fd, (off_t)0xC0000000L, SEEK_SET) == (off_t)0xC0000000L, "lseek past INT32_MAX");
        check(lseek(fd, 0, SEEK_CUR) == (off_t)0xC0000000L, "lseek SEEK_CUR past INT32_MAX");
        errno = 0;
        check(lseek(fd, (off_t)0x100000000001L, SEEK_SET) == -1 && errno == EINVAL,
              "lseek past the volume's limit is EINVAL");
        check(lseek(fd, 0, SEEK_CUR) == (off_t)0xC0000000L, "a refused lseek keeps the offset");
        check(ops->close(fd) == 0, "close del lector");
    }

    check(unlink(LIBCTEST_PATH) == 0, "unlink");
}

static void test_stdio_stream(void) {
    FILE* stream = fopen(LIBCTEST_PATH, "w");
    char line[32] = {0};

    check(stream != 0, "fopen w");
    if (stream == 0) {
        return;
    }
    check(fprintf(stream, "linea %d\n", 1) > 0, "fprintf");
    check(fclose(stream) == 0, "fclose");
    {
        /* A file fopen creates is 0666 less the umask (022 by default). */
        struct stat info;
        check(stat(LIBCTEST_PATH, &info) == 0 && (info.st_mode & 0777) == 0644, "fopen w creates 0644");
    }

    stream = fopen(LIBCTEST_PATH, "r");
    check(stream != 0, "fopen r");
    if (stream != 0) {
        check(fgets(line, sizeof(line), stream) != 0, "fgets");
        check(strcmp(line, "linea 1\n") == 0, "fgets contenido");
        check(fclose(stream) == 0, "fclose del lector");
    }
    check(remove(LIBCTEST_PATH) == 0, "remove");
}

/* La convencion POSIX: -1 y errno, no el -errno crudo del kernel. */
static void test_error_convention(void) {
    int fd = open("/no/existe/de/verdad", O_RDONLY);
    check(fd == -1, "open fallido devuelve -1");
    check(errno == ENOENT, "open fallido deja errno=ENOENT");

    errno = 0;
    check(close(4242) == -1, "close de fd invalido devuelve -1");
    check(errno == EBADF, "close invalido deja errno=EBADF");
}

static void test_directories(void) {
    DIR* directory = opendir("/bin");
    int entries = 0;

    check(directory != 0, "opendir");
    if (directory == 0) {
        return;
    }
    while (readdir(directory) != 0) {
        entries += 1;
    }
    check(entries > 0, "readdir devuelve entradas");
    check(closedir(directory) == 0, "closedir");
}

static void test_string_extra(void) {
    char buffer[64];
    char scratch[64];
    char* cursor = 0;
    char* token = 0;

    check(memchr("abcdef", 'c', 6) != 0, "memchr encuentra");
    check(memchr("abcdef", 'z', 6) == 0, "memchr no encuentra");
    check(strnlen("abc", 10) == 3, "strnlen corto");
    check(strnlen("abcdef", 3) == 3, "strnlen topeado");

    strcpy(buffer, "hola");
    strcat(buffer, " mundo");
    check(strcmp(buffer, "hola mundo") == 0, "strcat");
    strcpy(buffer, "hola");
    strncat(buffer, " mundo", 3);
    check(strcmp(buffer, "hola mu") == 0, "strncat");

    strcpy(scratch, "uno,dos,tres");
    token = strtok(scratch, ",");
    check(token != 0 && strcmp(token, "uno") == 0, "strtok primero");
    token = strtok(0, ",");
    check(token != 0 && strcmp(token, "dos") == 0, "strtok segundo");
    token = strtok(0, ",");
    check(token != 0 && strcmp(token, "tres") == 0, "strtok tercero");
    check(strtok(0, ",") == 0, "strtok agotado");

    strcpy(scratch, "a:b::c");
    cursor = scratch;
    check(strcmp(strsep(&cursor, ":"), "a") == 0, "strsep primero");
    check(strcmp(strsep(&cursor, ":"), "b") == 0, "strsep segundo");
    check(strcmp(strsep(&cursor, ":"), "") == 0, "strsep campo vacio");
    check(strcmp(strsep(&cursor, ":"), "c") == 0, "strsep ultimo");
    check(strsep(&cursor, ":") == 0, "strsep agotado");

    check(strcasestr("Hola Mundo", "mundo") != 0, "strcasestr encuentra");
    check(strcasestr("Hola Mundo", "chau") == 0, "strcasestr no encuentra");
}

static void test_stdlib_extra(void) {
    char* end = 0;
    void* aligned = 0;
    div_t quotient;

    check(strtoll("-9007199254740993", &end, 10) == -9007199254740993LL, "strtoll 64 bits");
    check(strtoull("18446744073709551615", &end, 10) == 18446744073709551615ULL,
          "strtoull maximo");
    check(strtol("0x1f", &end, 0) == 31, "strtol base automatica hex");
    check(strtol("017", &end, 0) == 15, "strtol base automatica octal");
    check(atol("-12345") == -12345L, "atol");
    check(atoll("-12345678901") == -12345678901LL, "atoll");
    check(labs(-7L) == 7L, "labs");
    check(llabs(-7LL) == 7LL, "llabs");

    quotient = div(7, 2);
    check(quotient.quot == 3 && quotient.rem == 1, "div");
    check(ldiv(-7L, 2L).quot == -3L, "ldiv");

    /* Desbordar tiene que saturar y avisar por ERANGE, no envolver. */
    errno = 0;
    check(strtoul("99999999999999999999999", &end, 10) == (unsigned long)-1,
          "strtoul satura");
    check(errno == ERANGE, "strtoul deja ERANGE");

    /* malloc alinea a 16: es el max_align_t de x86-64. */
    {
        void* blocks[8];
        int index = 0;
        int all_aligned = 1;
        for (index = 0; index < 8; ++index) {
            blocks[index] = malloc(index * 7 + 1);
            if (blocks[index] == 0 || ((unsigned long)blocks[index] & 15u) != 0) {
                all_aligned = 0;
            }
        }
        check(all_aligned, "malloc alinea a 16");
        for (index = 0; index < 8; ++index) {
            free(blocks[index]);
        }
    }

    check(posix_memalign(&aligned, 64, 1000) == 0, "posix_memalign");
    check(aligned != 0 && ((unsigned long)aligned & 63u) == 0, "posix_memalign alinea a 64");
    if (aligned != 0) {
        memset(aligned, 0xab, 1000);
        free(aligned);
    }
    check(posix_memalign(&aligned, 3, 16) != 0, "posix_memalign rechaza no potencia de dos");

    aligned = aligned_alloc(256, 512);
    check(aligned != 0 && ((unsigned long)aligned & 255u) == 0, "aligned_alloc");
    free(aligned);

    /* Intercalar alineadas y normales: free tiene que distinguirlas. */
    {
        void* a = aligned_alloc(128, 64);
        void* b = malloc(64);
        void* c = aligned_alloc(32, 64);
        check(a != 0 && b != 0 && c != 0, "mezcla alineada/normal");
        free(b);
        free(a);
        free(c);
    }
}

static void test_stdio_extra(void) {
    FILE* stream = fopen(LIBCTEST_PATH, "w");
    char line[64] = {0};
    int fd = -1;

    check(stream != 0, "fopen para stdio extra");
    if (stream == 0) {
        return;
    }
    check(fputc('A', stream) == 'A', "fputc");
    check(fileno(stream) >= 0, "fileno");
    check(fwrite("BCDEF\n", 1, 6, stream) == 6, "fwrite");
    check(fclose(stream) == 0, "fclose tras fputc");

    stream = fopen(LIBCTEST_PATH, "r");
    check(stream != 0, "fopen lectura");
    if (stream == 0) {
        return;
    }
    check(fgetc(stream) == 'A', "fgetc");
    check(ungetc('A', stream) == 'A', "ungetc");
    check(fgetc(stream) == 'A', "fgetc tras ungetc");
    check(getc(stream) == 'B', "getc");
    check(ftell(stream) == 2, "ftell cuenta el buffer");
    rewind(stream);
    check(ftell(stream) == 0, "rewind");
    check(fgets(line, sizeof(line), stream) != 0 && strcmp(line, "ABCDEF\n") == 0,
          "fgets con buffer");
    check(fseeko(stream, 2, SEEK_SET) == 0 && ftello(stream) == 2, "fseeko/ftello");
    check(setvbuf(stream, 0, _IONBF, 0) == 0, "setvbuf aceptado");
    check(fclose(stream) == 0, "fclose lectura");

    fd = open(LIBCTEST_PATH, O_RDONLY);
    check(fd >= 0, "open para fdopen");
    if (fd >= 0) {
        FILE* adopted = fdopen(fd, "r");
        check(adopted != 0, "fdopen");
        if (adopted != 0) {
            check(fgetc(adopted) == 'A', "fgetc sobre fdopen");
            fclose(adopted);
        } else {
            close(fd);
        }
    }
    unlink(LIBCTEST_PATH);
}

#define LIBCTEST_REOPEN_PATH "/tmp/libctest-reopen.txt"

/* freopen keeps the FILE and, for stdin, descriptor 0; realpath gives the
 * canonical absolute name. A compiler (TCC) uses both: -run reopens stdin, and
 * #pragma once compares files by their real path. */
static void test_reopen_and_realpath(void) {
    char line[64] = {0};
    char resolved[PATH_MAX] = {0};
    char saved_cwd[PATH_MAX] = {0};
    char* allocated = 0;
    FILE* stream = fopen(LIBCTEST_REOPEN_PATH, "w");
    int saved_stdin = -1;

    check(stream != 0, "fopen for freopen");
    if (stream == 0) {
        return;
    }
    check(fputs("first\n", stream) >= 0, "fputs before freopen");
    check(freopen(LIBCTEST_REOPEN_PATH, "r", stream) == stream, "freopen keeps the FILE");
    check(fgets(line, sizeof(line), stream) != 0 && strcmp(line, "first\n") == 0,
          "freopen flushed the writes and reads the file");
    check(fgetc(stream) == EOF && feof(stream), "end of file after freopen");
    fclose(stream);

    saved_stdin = dup(0);
    check(saved_stdin >= 0, "dup stdin");
    if (saved_stdin >= 0) {
        check(freopen(LIBCTEST_REOPEN_PATH, "r", stdin) == stdin, "freopen stdin");
        check(fileno(stdin) == 0, "stdin stays descriptor 0");
        check(fgetc(stdin) == 'f', "stdin reads the reopened file");
        check(dup2(saved_stdin, 0) == 0, "stdin restored");
        close(saved_stdin);
    }

    check(realpath("/tmp/./libctest-reopen.txt", resolved) == resolved &&
              strcmp(resolved, LIBCTEST_REOPEN_PATH) == 0,
          "realpath drops .");
    allocated = realpath("//tmp/../tmp//libctest-reopen.txt", 0);
    check(allocated != 0 && strcmp(allocated, LIBCTEST_REOPEN_PATH) == 0,
          "realpath drops .. and repeated slashes, and allocates");
    free(allocated);
    check(realpath("/..", resolved) != 0 && strcmp(resolved, "/") == 0, "realpath of /..");
    if (getcwd(saved_cwd, sizeof(saved_cwd)) != 0 && chdir("/tmp") == 0) {
        check(realpath("libctest-reopen.txt", resolved) != 0 &&
                  strcmp(resolved, LIBCTEST_REOPEN_PATH) == 0,
              "realpath of a relative path");
        check(chdir(saved_cwd) == 0, "chdir back");
    } else {
        check(0, "getcwd/chdir for relative realpath");
    }
    errno = 0;
    check(realpath("/tmp/libctest-missing", resolved) == 0 && errno == ENOENT,
          "realpath of a missing path is ENOENT");
    errno = 0;
    check(realpath(0, resolved) == 0 && errno == EINVAL, "realpath(NULL) is EINVAL");
    unlink(LIBCTEST_REOPEN_PATH);
}

static void test_scan(void) {
    int a = 0;
    int b = 0;
    unsigned int hex = 0;
    char word[32] = {0};
    char letter = 0;
    char set[32] = {0};
    int consumed = 0;

    check(sscanf("12 34", "%d %d", &a, &b) == 2 && a == 12 && b == 34, "sscanf dos enteros");
    check(sscanf("ff", "%x", &hex) == 1 && hex == 255u, "sscanf hex");
    check(sscanf("hola mundo", "%s", word) == 1 && strcmp(word, "hola") == 0, "sscanf cadena");
    check(sscanf("abc", "%c", &letter) == 1 && letter == 'a', "sscanf caracter");
    check(sscanf("12345", "%3d", &a) == 1 && a == 123, "sscanf con ancho");
    check(sscanf("9 8", "%*d %d", &a) == 1 && a == 8, "sscanf con supresion");
    check(sscanf("clave=valor", "%[^=]", set) == 1 && strcmp(set, "clave") == 0,
          "sscanf scanset negado");
    check(sscanf("abc123", "%[a-z]", set) == 1 && strcmp(set, "abc") == 0,
          "sscanf scanset con rango");
    check(sscanf("ab 7", "%s %n%d", word, &consumed, &a) == 2 && consumed == 3 && a == 7,
          "sscanf con %n");
    check(sscanf("x=5", "x=%d", &a) == 1 && a == 5, "sscanf con literal");
    check(sscanf("nada", "%d", &a) == 0, "sscanf sin coincidencia");

    {
        long long big = 0;
        check(sscanf("-9007199254740993", "%lld", &big) == 1 &&
                  big == -9007199254740993LL,
              "sscanf %lld");
    }
}

static void test_time(void) {
    struct tm fields;
    struct tm roundtrip;
    char text[64];
    time_t stamp = 0;

    memset(&fields, 0, sizeof(fields));
    fields.tm_year = 2026 - 1900;
    fields.tm_mon = 8;   /* septiembre */
    fields.tm_mday = 3;
    fields.tm_hour = 14;
    fields.tm_min = 30;
    fields.tm_sec = 15;

    stamp = timegm(&fields);
    check(stamp == 1788445815L, "timegm contra un valor conocido");
    check(fields.tm_wday == 4, "timegm normaliza el dia de semana (jueves)");

    check(gmtime_r(&stamp, &roundtrip) != 0, "gmtime_r");
    check(roundtrip.tm_year == 2026 - 1900 && roundtrip.tm_mon == 8 &&
              roundtrip.tm_mday == 3 && roundtrip.tm_hour == 14 &&
              roundtrip.tm_min == 30 && roundtrip.tm_sec == 15,
          "gmtime_r revierte a timegm");
    check(roundtrip.tm_yday == 245, "tm_yday");

    check(strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &roundtrip) == 19,
          "strftime devuelve el largo");
    check(strcmp(text, "2026-09-03 14:30:15") == 0, "strftime formatea");
    check(strftime(text, sizeof(text), "%F %T", &roundtrip) == 19, "strftime %F %T");
    check(strcmp(text, "2026-09-03 14:30:15") == 0, "strftime %F %T contenido");
    check(strftime(text, sizeof(text), "%a %b", &roundtrip) > 0, "strftime nombres");
    check(strcmp(text, "Thu Sep") == 0, "strftime nombres contenido");
    check(strftime(text, 4, "%Y", &roundtrip) == 0, "strftime avisa si no entra");

    /* La epoca misma, y una fecha anterior a 1970 (division hacia abajo). */
    {
        time_t epoch = 0;
        check(gmtime_r(&epoch, &roundtrip) != 0 && roundtrip.tm_year == 70 &&
                  roundtrip.tm_mon == 0 && roundtrip.tm_mday == 1 &&
                  roundtrip.tm_wday == 4,
              "gmtime_r en la epoca");
    }
    {
        time_t before = -86400L;
        check(gmtime_r(&before, &roundtrip) != 0 && roundtrip.tm_year == 69 &&
                  roundtrip.tm_mon == 11 && roundtrip.tm_mday == 31 &&
                  roundtrip.tm_hour == 0,
              "gmtime_r antes de 1970");
    }

    /* time() tiene que dar una fecha de verdad, no el uptime. */
    {
        const time_t now = time(0);
        check(now > 1735689600L, "time() devuelve epoca real, no uptime");
    }

    {
        const char* saved_tz = getenv("TZ");
        char saved_buf[64] = {};
        int had_tz = 0;
        if (saved_tz != 0) {
            snprintf(saved_buf, sizeof(saved_buf), "%s", saved_tz);
            had_tz = 1;
        }

        check(setenv("TZ", "UTC0", 1) == 0, "setenv TZ=UTC0");
        tzset();
        check(mktime(&fields) == stamp, "mktime matches timegm in UTC0");
        check(localtime(&stamp) != 0, "localtime");

        /* Negative offset: <-03>3 (UTC-3). */
        check(setenv("TZ", "<-03>3", 1) == 0, "setenv TZ=<-03>3");
        tzset();
        check(timezone == 10800L, "timezone for <-03>3");
        check(daylight == 0, "daylight for <-03>3");
        check(strcmp(tzname[0], "-03") == 0, "tzname[0] for <-03>3");
        {
            struct tm local = {};
            struct timeval tv = {};
            struct timezone tz = {};
            check(localtime_r(&stamp, &local) != 0, "localtime_r <-03>3");
            check(local.tm_hour == 11 && local.tm_min == 30 && local.tm_mday == 3,
                  "localtime_r hour in <-03>3");
            check(local.tm_gmtoff == -10800L, "tm_gmtoff in <-03>3");
            check(local.tm_zone != 0 && strcmp(local.tm_zone, "-03") == 0, "tm_zone in <-03>3");
            check(strftime(text, sizeof(text), "%z %Z", &local) == 9, "strftime %z %Z <-03>3");
            check(strcmp(text, "-0300 -03") == 0, "strftime %z %Z text <-03>3");
            check(mktime(&local) == stamp, "mktime(localtime(t)) == t in <-03>3");
            check(gettimeofday(&tv, &tz) == 0 && tz.tz_minuteswest == 180 && tz.tz_dsttime == 0,
                  "gettimeofday timezone in <-03>3");
        }

        /* Positive offset: CET-1 (UTC+1). */
        check(setenv("TZ", "CET-1", 1) == 0, "setenv TZ=CET-1");
        tzset();
        check(timezone == -3600L, "timezone for CET-1");
        check(strcmp(tzname[0], "CET") == 0, "tzname[0] for CET-1");
        {
            struct tm local = {};
            check(localtime_r(&stamp, &local) != 0, "localtime_r CET-1");
            check(local.tm_hour == 15 && local.tm_min == 30, "localtime_r hour in CET-1");
            check(local.tm_gmtoff == 3600L, "tm_gmtoff in CET-1");
            check(strftime(text, sizeof(text), "%z %Z", &local) == 9, "strftime %z %Z CET-1");
            check(strcmp(text, "+0100 CET") == 0, "strftime %z %Z text CET-1");
            check(mktime(&local) == stamp, "mktime(localtime(t)) == t in CET-1");
        }

        if (had_tz) {
            (void)setenv("TZ", saved_buf, 1);
        } else {
            (void)unsetenv("TZ");
        }
        tzset();
    }
}

/* Punto flotante. El arbol se compila con SSE2, asi que un port encuentra el
 * double entero: el ABI (los argumentos en xmm0..7), la libm de runtime/math.c
 * y el formateo de stdio. Sin eso esto no linkeaba, no fallaba: cada operacion
 * quedaba como una llamada a un helper de soft-float que nadie define. */
/* setenv and unsetenv for any name, reflected in getenv and environ. */
static void test_environment(void) {
    int found = 0;
    char** entry = 0;
    const char* home = getenv("HOME");
    check(home != 0, "getenv HOME before any setenv");
    check(getenv("SAVANXP_ENV_TEST") == 0, "an unset name reads as absent");
    check(setenv("SAVANXP_ENV_TEST", "one", 1) == 0, "setenv a new name");
    check(getenv("SAVANXP_ENV_TEST") != 0 && strcmp(getenv("SAVANXP_ENV_TEST"), "one") == 0,
          "getenv reads what setenv wrote");
    check(setenv("SAVANXP_ENV_TEST", "two", 0) == 0 &&
          strcmp(getenv("SAVANXP_ENV_TEST"), "one") == 0, "overwrite 0 keeps the value");
    check(setenv("SAVANXP_ENV_TEST", "two", 1) == 0 &&
          strcmp(getenv("SAVANXP_ENV_TEST"), "two") == 0, "overwrite 1 replaces it");
    for (entry = environ; entry != 0 && *entry != 0; ++entry) {
        if (strcmp(*entry, "SAVANXP_ENV_TEST=two") == 0) {
            found = 1;
        }
    }
    check(found, "setenv shows in environ");
    errno = 0;
    check(setenv("BAD=NAME", "x", 1) == -1 && errno == EINVAL, "setenv refuses a name with =");
    check(unsetenv("SAVANXP_ENV_TEST") == 0 && getenv("SAVANXP_ENV_TEST") == 0,
          "unsetenv removes the name");
    check(getenv("HOME") != 0 && strcmp(getenv("HOME"), home) == 0,
          "unrelated names are untouched");
}

static void test_float(void) {
    char text[64] = {};
    char* end = 0;
    double parsed = 0.0;
    volatile double tenth = 0.1;
    volatile double fifth = 0.2;

    check(snprintf(text, sizeof(text), "%.2f", 3.14159) == 4, "snprintf %f devuelve el largo");
    check(strcmp(text, "3.14") == 0, "snprintf redondea a dos decimales");
    snprintf(text, sizeof(text), "%.2f", 0.999);
    check(strcmp(text, "1.00") == 0, "el redondeo acarrea hacia la parte entera");
    snprintf(text, sizeof(text), "%g", 1.5e-7);
    check(strchr(text, 'e') != 0, "%g cae en notacion exponencial");

    check(strtod("2.5", &end) == 2.5 && end != 0 && *end == 0, "strtod");
    check(strtod("-1.25e2xyz", &end) == -125.0 && end != 0 && *end == 'x',
          "strtod con exponente y sobrante");
    check(sscanf("6.25", "%lf", &parsed) == 1 && parsed == 6.25, "sscanf %lf");
    check(strtold("-0.75e1z", &end) == -7.5L && end != 0 && *end == 'z', "strtold");
    check(ldexpl(1.5L, 3) == 12.0L && ldexpl(1.0L, -1) == 0.5L, "ldexpl");
    check(ldexpl(1.0L, 16383) > 1e4000L, "ldexpl reaches the extended range");
    check(isinf(ldexpl(1.0L, 16384)), "ldexpl overflows to infinity");

    check(sqrt(2.25) == 1.5, "sqrt");
    check(pow(2.0, 10.0) == 1024.0, "pow");
    check(floor(-1.5) == -2.0 && ceil(-1.5) == -1.0, "floor/ceil");
    check(fabs(-2.5) == 2.5, "fabs");
    check(fmin(2.0, hypot(3.0, 4.0)) == 2.0, "dobles como argumento y como retorno");

    /* IEEE-754 de verdad, no decimal: 0.1+0.2 NO es 0.3 exacto (eso es lo que
     * distingue esto del motor decimal de la calculadora), pero redondeado a
     * dos decimales tiene que dar 0.30. */
    check(tenth + fifth != 0.3, "la suma es binaria, no decimal");
    snprintf(text, sizeof(text), "%.2f", tenth + fifth);
    check(strcmp(text, "0.30") == 0, "0.1+0.2 formatea 0.30");
}

/* getrandom(2) and getentropy(3) over the kernel generator, as a port calls
 * them (OpenSSL's seed source does). */
/* gettimeofday and CLOCK_REALTIME are the date, as time() is, not the time
 * since boot; CLOCK_MONOTONIC is. QEMU's RTC holds the host's date. */
static void test_wall_clock(void) {
    struct timeval tv;
    struct timespec ts;
    const time_t now = time(0);

    check(now > 1700000000L, "time gives the date");
    check(gettimeofday(&tv, 0) == 0 && tv.tv_sec >= now && tv.tv_sec - now < 3, "gettimeofday gives the date");
    check(tv.tv_usec >= 0 && tv.tv_usec < 1000000L, "gettimeofday microseconds");
    check(clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec >= now && ts.tv_sec - now < 3,
          "CLOCK_REALTIME gives the date");
    check(clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_sec < 1000000L, "CLOCK_MONOTONIC counts from boot");

    /* One clock: for a little over a second, so the loop always crosses a
     * second's edge, a reading of gettimeofday() or CLOCK_REALTIME taken after
     * time() never gives an earlier second, and time() after them never an
     * earlier one either. They once read two clocks a second apart. */
    {
        struct timespec start;
        struct timespec current;
        int ordered = 1;
        long rounds = 0;

        clock_gettime(CLOCK_MONOTONIC, &start);
        do {
            const time_t before = time(0);
            time_t after;
            gettimeofday(&tv, 0);
            clock_gettime(CLOCK_REALTIME, &ts);
            after = time(0);
            if (tv.tv_sec < before || ts.tv_sec < tv.tv_sec || after < ts.tv_sec) {
                ordered = 0;
            }
            ++rounds;
            clock_gettime(CLOCK_MONOTONIC, &current);
        } while (ordered && (current.tv_sec - start.tv_sec) * 1000L +
                                    (current.tv_nsec - start.tv_nsec) / 1000000L < 1200L);
        check(ordered && rounds > 10, "time, gettimeofday and CLOCK_REALTIME are one clock");
    }
}

static void test_random(void) {
    static unsigned char big[5000];
    unsigned char a[32];
    unsigned char b[32];

    memset(a, 0, sizeof(a));
    memset(b, 0, sizeof(b));
    check(getentropy(a, sizeof(a)) == 0, "getentropy");
    check(getentropy(b, sizeof(b)) == 0, "getentropy otra vez");
    check(memcmp(a, b, sizeof(a)) != 0, "getentropy no repite");
    errno = 0;
    check(getentropy(big, 257) == -1 && errno == EINVAL, "getentropy pasado 256 es EINVAL");
    check(getrandom(big, sizeof(big), 0) == 4096, "getrandom corto en 4096");
    check(getrandom(big, 16, GRND_NONBLOCK | GRND_RANDOM) == 16, "getrandom con flags conocidas");
    errno = 0;
    check(getrandom(big, 16, 0x80) == -1 && errno == EINVAL, "getrandom con flags desconocidas");
    check(getrandom(big, 0, 0) == 0, "getrandom de cero bytes");
}

/* ISO C's rand: within [0, RAND_MAX], repeatable from a seed, and before any
 * srand the same as after srand(1). It runs first, so no call precedes it. */
static void test_rand(void) {
    int first[4];
    int again[4];
    int distinct = 0;

    for (int i = 0; i < 4; ++i) {
        first[i] = rand();
        check(first[i] >= 0 && first[i] <= RAND_MAX, "rand within [0, RAND_MAX]");
    }
    srand(1);
    for (int i = 0; i < 4; ++i) {
        again[i] = rand();
    }
    check(memcmp(first, again, sizeof(first)) == 0, "rand before srand is srand(1)");
    srand(42);
    for (int i = 0; i < 4; ++i) {
        first[i] = rand();
        distinct += i > 0 && first[i] != first[i - 1];
    }
    srand(42);
    for (int i = 0; i < 4; ++i) {
        again[i] = rand();
    }
    check(memcmp(first, again, sizeof(first)) == 0, "srand repeats its sequence");
    check(distinct == 3, "rand varies");
}

/* futimens and utimensat: the modification time, as stat reads it back. */
static void test_file_times(void) {
    const char* path = "/tmp/libctest-times.txt";
    struct timespec times[2];
    struct stat info;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    check(fd >= 0, "times: create");
    if (fd < 0) {
        return;
    }
    times[0].tv_sec = 0;
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = 1234567890;
    times[1].tv_nsec = 0;
    check(futimens(fd, times) == 0, "futimens");
    check(fstat(fd, &info) == 0 && info.st_mtime == 1234567890, "futimens: fstat sees it");
    times[1].tv_nsec = UTIME_OMIT;
    check(futimens(fd, times) == 0 && fstat(fd, &info) == 0 && info.st_mtime == 1234567890, "UTIME_OMIT keeps it");
    times[1].tv_nsec = 1000000000;
    check(futimens(fd, times) == -1 && errno == EINVAL, "futimens: bad nanoseconds is EINVAL");
    close(fd);
    times[1].tv_sec = 1500000000;
    times[1].tv_nsec = 0;
    check(utimensat(AT_FDCWD, path, times, 0) == 0, "utimensat");
    check(stat(path, &info) == 0 && info.st_mtime == 1500000000, "utimensat: stat sees it");
    check(utimensat(AT_FDCWD, "/tmp/libctest-no-such", times, 0) == -1 && errno == ENOENT, "utimensat: ENOENT");
    check(futimens(-1, times) == -1 && errno == EBADF, "futimens: EBADF");
    unlink(path);
}

/* pread and pwrite: at an offset, the descriptor's own offset untouched. */
static void test_positioned_io(void) {
    const char* path = "/tmp/libctest-at.txt";
    char buffer[16];
    int pipe_fds[2];
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);

    check(fd >= 0 && write(fd, "0123456789", 10) == 10, "pread: file written");
    if (fd < 0) {
        return;
    }
    check(lseek(fd, 2, SEEK_SET) == 2, "pread: seek to 2");
    check(pwrite(fd, "AB", 2, 6) == 2, "pwrite");
    check(pread(fd, buffer, 4, 5) == 4 && memcmp(buffer, "5AB8", 4) == 0, "pread sees the pwrite");
    check(lseek(fd, 0, SEEK_CUR) == 2, "pread and pwrite leave the offset");
    check(read(fd, buffer, 1) == 1 && buffer[0] == '2', "read goes on from the offset");
    check(pread(fd, buffer, sizeof(buffer), 8) == 2, "pread: short at the end");
    check(pread(fd, buffer, sizeof(buffer), 10) == 0, "pread: 0 at the end");
    check(pread(fd, buffer, 1, -1) == -1 && errno == EINVAL, "pread: negative offset is EINVAL");
    close(fd);
    fd = open(path, O_RDONLY);
    check(fd >= 0 && pwrite(fd, "x", 1, 0) == -1 && errno == EBADF, "pwrite on a read-only descriptor: EBADF");
    if (fd >= 0) {
        close(fd);
    }
    fd = open(path, O_RDWR | O_APPEND);
    check(fd >= 0 && pwrite(fd, "Q", 1, 0) == 1, "pwrite on O_APPEND");
    check(fd >= 0 && pread(fd, buffer, 2, 0) == 2 && buffer[0] == 'Q' && lseek(fd, 0, SEEK_END) == 10,
          "pwrite on O_APPEND writes at its offset, as POSIX states");
    if (fd >= 0) {
        close(fd);
    }
    check(pipe(pipe_fds) == 0, "pread: pipe");
    check(pread(pipe_fds[0], buffer, 1, 0) == -1 && errno == ESPIPE, "pread on a pipe: ESPIPE");
    check(pwrite(pipe_fds[1], "x", 1, 0) == -1 && errno == ESPIPE, "pwrite on a pipe: ESPIPE");
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    unlink(path);
}

/* symlink, readlink and lstat on /tmp, which is on the root volume. */
static void test_symlinks(void) {
    const char* file = "/tmp/libctest-link-target.txt";
    const char* link = "/tmp/libctest-link";
    struct stat info;
    char buffer[64];
    ssize_t length;
    int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    check(fd >= 0 && write(fd, "linked", 6) == 6, "symlink: target created");
    if (fd >= 0) {
        close(fd);
    }
    unlink(link);
    if (symlink("libctest-link-target.txt", link) == -1 && errno == EPERM) {
        /* A root volume whose format has no links (SxFS v2). */
        printf("libctest: symlink: the root volume has no symbolic links, skipped\n");
        unlink(file);
        return;
    }
    check(lstat(link, &info) == 0 && S_ISLNK(info.st_mode) && info.st_size == 24, "lstat sees the link");
    check(stat(link, &info) == 0 && S_ISREG(info.st_mode) && info.st_size == 6, "stat follows it");
    length = readlink(link, buffer, sizeof(buffer));
    check(length == 24 && memcmp(buffer, "libctest-link-target.txt", 24) == 0, "readlink");
    check(readlink(file, buffer, sizeof(buffer)) == -1 && errno == EINVAL, "readlink of a file is EINVAL");
    fd = open(link, O_RDONLY);
    check(fd >= 0 && read(fd, buffer, sizeof(buffer)) == 6 && memcmp(buffer, "linked", 6) == 0,
          "open reads through the link");
    if (fd >= 0) {
        close(fd);
    }
    check(symlink("x", link) == -1 && errno == EEXIST, "symlink: EEXIST");
    check(unlink(link) == 0 && lstat(link, &info) == -1 && errno == ENOENT, "unlink removes the link");
    check(stat(file, &info) == 0 && info.st_size == 6, "and leaves the target");

    check(symlink("/tmp/libctest-no-such", link) == 0, "a dangling link");
    check(open(link, O_RDONLY) == -1 && errno == ENOENT, "open of a dangling link is ENOENT");
    check(lstat(link, &info) == 0 && S_ISLNK(info.st_mode), "lstat still sees it");
    unlink(link);
    check(symlink("libctest-link", link) == 0, "a link to itself");
    check(open(link, O_RDONLY) == -1 && errno == ELOOP, "open of a loop is ELOOP");
    check(unlink(link) == 0, "unlink of the loop");
    unlink(file);
}

int main(void) {
    const struct file_ops ops = {
        .close = close,
        .read = read,
        .write = write,
        .remove = "campo llamado remove",
    };

    test_rand();
    test_string_and_memory();
    test_string_extra();
    test_format();
    test_sorting();
    test_stdlib_extra();
    test_files(&ops);
    test_stdio_stream();
    test_stdio_extra();
    test_reopen_and_realpath();
    test_scan();
    test_time();
    test_environment();
    test_float();
    test_error_convention();
    test_directories();
    test_random();
    test_wall_clock();
    test_file_times();
    test_positioned_io();
    test_symlinks();

    check(getpid() > 0, "getpid");
    check(strcmp(ops.remove, "campo llamado remove") == 0, "campo remove intacto");

    if (g_failures != 0) {
        printf("LIBCTEST FAIL (%d)\n", g_failures);
        return 1;
    }
    printf("LIBCTEST PASS\n");
    return 0;
}
