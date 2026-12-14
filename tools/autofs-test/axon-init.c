/* Only for a disposable AxonOS test initfs with no attached disks.
 * This replaces PID 1 in that private image, never in the production image. */
#include <unistd.h>
#include <stdio.h>
#include <fcntl.h>

int main(void)
{
    static const char marker[] = "AUTOFS_AXON_FIXTURE_START\n";
    int console = open("/dev/console", O_RDWR);
    if (console >= 0) {
        for (int fd = 0; fd <= 2; fd++)
            if (dup2(console, fd) < 0)
                return 125;
        if (console > 2)
            close(console);
    }
    if (write(1, marker, sizeof(marker) - 1) < 0)
        return 126;
    execl("/autofs-guest", "autofs-guest",
          "--i-am-in-a-disposable-guest", (char *)NULL);
    perror("AUTOFS_AXON_FIXTURE_EXEC");
    return 127;
}
