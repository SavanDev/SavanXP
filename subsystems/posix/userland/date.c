#include "libc.h"
#include <time.h>

/* Print local time (or UTC with -u); six arguments set the RTC in UTC. */

static int parse_uint(const char *text, unsigned int *value)
{
    unsigned int result = 0;
    size_t index = 0;

    if (text == 0 || text[0] == '\0')
    {
        return 0;
    }
    while (text[index] != '\0')
    {
        if (text[index] < '0' || text[index] > '9')
        {
            return 0;
        }
        result = result * 10u + (unsigned int)(text[index] - '0');
        ++index;
    }
    *value = result;
    return 1;
}

static void print_realtime(const struct savanxp_realtime *now)
{
    printf("%04u-%02u-%02u %02u:%02u:%02u UTC\n",
           (unsigned int)now->year,
           (unsigned int)now->month,
           (unsigned int)now->day,
           (unsigned int)now->hour,
           (unsigned int)now->minute,
           (unsigned int)now->second);
}

static int print_formatted_time(int utc)
{
    time_t now = 0;
    struct tm fields = {0};
    char text[64] = {0};

    if (time(&now) == (time_t)-1)
    {
        eprintf("date: realtime clock unavailable\n");
        return 1;
    }
    if ((utc ? gmtime_r(&now, &fields) : localtime_r(&now, &fields)) == 0)
    {
        eprintf("date: failed to format time\n");
        return 1;
    }
    if (strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S %Z", &fields) == 0)
    {
        eprintf("date: failed to format time\n");
        return 1;
    }
    printf("%s\n", text);
    return 0;
}

int main(int argc, char **argv)
{
    struct savanxp_realtime now;
    long status;

    if (argc == 1)
    {
        return print_formatted_time(0);
    }
    if (argc == 2 && strcmp(argv[1], "-u") == 0)
    {
        return print_formatted_time(1);
    }
    if (argc == 7)
    {
        unsigned int fields[6];
        int index;

        for (index = 0; index < 6; ++index)
        {
            if (!parse_uint(argv[index + 1], &fields[index]))
            {
                puts_fd(2, "usage: date [-u | YYYY MM DD HH MM SS]\n");
                return 1;
            }
        }
        memset(&now, 0, sizeof(now));
        now.year = (uint16_t)fields[0];
        now.month = (uint8_t)fields[1];
        now.day = (uint8_t)fields[2];
        now.hour = (uint8_t)fields[3];
        now.minute = (uint8_t)fields[4];
        now.second = (uint8_t)fields[5];
        status = set_realtime(&now);
        if (status != 0)
        {
            eprintf("date: failed to set (%s)\n", result_error_string(status));
            return 1;
        }
        memset(&now, 0, sizeof(now));
        status = realtime(&now);
        if (status != 0 || now.valid == 0)
        {
            eprintf("date: set but failed to read back (%s)\n", result_error_string(status));
            return 1;
        }
        print_realtime(&now);
        return 0;
    }
    puts_fd(2, "usage: date [-u | YYYY MM DD HH MM SS]\n");
    return 1;
}
