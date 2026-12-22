/* Run in a guest to identify the failing Unix98 PTY operation. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static void result(const char *name, int rc)
{
    int e = errno;
    printf("%s: rc=%d errno=%d (%s)\n", name, rc, e, strerror(e));
    fflush(stdout);
}

int main(int argc, char **argv)
{
    struct termios term;
    struct winsize ws;
    struct stat st;
    unsigned int index = 0;
    int master, slave, peer;
    char *name;

    if (argc == 2 && strcmp(argv[1], "--exec-no-ctty") == 0) {
        int fd = open("/dev/tty", O_RDWR | O_NOCTTY);
        if (fd >= 0) { close(fd); return 20; }
        return errno == ENXIO ? 0 : 21;
    }
    if (argc == 2 && strcmp(argv[1], "--exec-has-ctty") == 0) {
        int fd = open("/dev/tty", O_RDWR | O_NOCTTY);
        if (fd < 0) return 26;
        close(fd);
        return 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    /* A slave inherited on stdin does not become a controlling tty on exec. */
    pid_t check = fork();
    if (check < 0) return 1;
    if (check == 0) {
        if (setsid() < 0) _exit(22);
        int m, s;
        if (openpty(&m, &s, NULL, NULL, NULL) != 0) _exit(23);
        if (dup2(s, 0) < 0) _exit(24);
        if (s != 0) close(s);
        execl(argv[0], argv[0], "--exec-no-ctty", (char *)NULL);
        _exit(25);
    }
    int check_status = 0;
    if (waitpid(check, &check_status, 0) != check ||
        !WIFEXITED(check_status) || WEXITSTATUS(check_status)) {
        printf("exec no ctty: FAIL status=%d\n", check_status);
        return 1;
    }
    puts("exec no ctty: PASS");
    check = fork();
    if (check < 0) return 1;
    if (check == 0) {
        if (setsid() < 0) _exit(27);
        int m, s;
        char path[128];
        if (openpty(&m, &s, path, NULL, NULL) != 0) _exit(28);
        close(s);
        s = open(path, O_RDWR);
        if (s < 0 || dup2(s, 0) < 0) _exit(29);
        if (s != 0) close(s);
        execl(argv[0], argv[0], "--exec-has-ctty", (char *)NULL);
        _exit(30);
    }
    check_status = 0;
    if (waitpid(check, &check_status, 0) != check ||
        !WIFEXITED(check_status) || WEXITSTATUS(check_status)) {
        printf("exec keeps ctty: FAIL status=%d\n", check_status);
        return 1;
    }
    puts("exec keeps ctty: PASS");
    errno = 0;
    master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    result("posix_openpt", master);
    if (master < 0) return 1;
    errno = 0; result("TIOCGPTN", ioctl(master, TIOCGPTN, &index));
    printf("pty index=%u\n", index);
    errno = 0; result("grantpt", grantpt(master));
    errno = 0; result("unlockpt", unlockpt(master));
    int packet = 1;
    errno = 0; result("TIOCPKT enable", ioctl(master, TIOCPKT, &packet));
#ifdef TIOCGPKT
    int packet_state = -1;
    errno = 0; result("TIOCGPKT", ioctl(master, TIOCGPKT, &packet_state));
    printf("packet mode=%d\n", packet_state);
#endif
    errno = 0; name = ptsname(master);
    printf("ptsname: %s errno=%d\n", name ? name : "(null)", errno);
    if (!name) return 1;
    errno = 0; result("stat slave", stat(name, &st));
    errno = 0; slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
    result("open slave", slave);
    errno = 0; result("TCGETS master", tcgetattr(master, &term));
    if (slave >= 0) {
        errno = 0; result("TCGETS slave", tcgetattr(slave, &term));
        errno = 0; result("TIOCGWINSZ slave", ioctl(slave, TIOCGWINSZ, &ws));
        char bytes[8] = {0};
        ssize_t written = write(slave, "ABC", 3);
        errno = 0;
        ssize_t read_count = read(master, bytes, sizeof(bytes));
        printf("packet write=%ld read=%ld header=%u data=%.*s errno=%d\n",
               (long)written, (long)read_count, (unsigned char)bytes[0],
               read_count > 1 ? (int)(read_count - 1) : 0, bytes + 1, errno);
        errno = 0; result("tcflush slave input", tcflush(slave, TCIFLUSH));
        int flags = fcntl(master, F_GETFL);
        if (flags >= 0) (void)fcntl(master, F_SETFL, flags | O_NONBLOCK);
        errno = 0; read_count = read(master, bytes, sizeof(bytes));
        printf("packet flush read=%ld header=%u errno=%d\n",
               (long)read_count, (unsigned char)bytes[0], errno);
    }
#ifdef TIOCGPTPEER
    errno = 0; peer = ioctl(master, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
    result("TIOCGPTPEER", peer);
    if (peer >= 0) close(peer);
#else
    peer = -1;
    (void)peer;
#endif
    if (slave >= 0) close(slave);
    close(master);
    /* xterm opens the slave in a new session after the child closes its
     * inherited master; the parent's master must keep the pair alive. */
    char tty_name[128] = {0};
    errno = 0;
    if (openpty(&master, &slave, tty_name, NULL, NULL) != 0) {
        perror("xterm openpty");
        return 1;
    }
    printf("xterm openpty: master=%d slave=%d path=%s\n", master, slave, tty_name);
    close(slave);
    pid_t pid = fork();
    if (pid < 0) { puts("xterm fork: FAIL"); return 1; }
    if (pid == 0) {
        if (setsid() < 0) _exit(10);
        close(master);
        int fd = open(tty_name, O_RDWR);
        if (fd < 0) { perror("xterm child open slave"); _exit(11); }
        int ctty = open("/dev/tty", O_RDWR);
        if (ctty < 0) { perror("xterm child open /dev/tty"); _exit(12); }
        close(ctty);
        close(fd);
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("xterm fork: FAIL status=%d\n", status);
        close(master);
        return 1;
    }
    close(master);
    puts("xterm fork: PASS");
    return 0;
}
