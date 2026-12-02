/* Launch the client in a window and expose its console to QEMU's serial log.
 * It passes no -basedir or -rodir, as the Start menu does not, so the smoke
 * covers the profile and /games/xash3d defaults. Its own arguments go to the
 * client before the map, which is how the smoke selects ref_gl. --map NAME
 * replaces c0a0; QEMU's keyboard has no key for the engine's "+". */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int serial = open("/dev/serial", O_WRONLY);
    if (serial < 0 || dup2(serial, 1) < 0 || dup2(serial, 2) < 0)
        return 1;
    close(serial);
    char *fixed[] = {
        "/bin/xash3d-client", "-windowed", "-width", "640", "-height", "480", "-dev", "2",
    };
    char *map[] = {"+sv_lan", "1", "+map", "c0a0"};
    char *args[32];
    int count = 0;
    for (unsigned i = 0; i < sizeof(fixed) / sizeof(*fixed); ++i)
        args[count++] = fixed[i];
    for (int i = 1; i < argc && count < 27; ++i) {
        if (strcmp(argv[i], "--map") == 0 && i + 1 < argc)
            map[3] = argv[++i];
        else
            args[count++] = argv[i];
    }
    for (unsigned i = 0; i < sizeof(map) / sizeof(*map); ++i)
        args[count++] = map[i];
    args[count] = 0;
    return execv(args[0], args);
}
