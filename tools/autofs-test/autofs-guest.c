#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/auto_dev-ioctl.h>
#include <linux/magic.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sched.h>
#include <unistd.h>

/* Deliberately no user-supplied mountpoint: only a fresh directory in /run. */
static char base[] = "/run/autofs-guest-XXXXXX";
static char target[sizeof(base) + 16];
static int devfd = -1, mountfd = -1, pipefd[2] = { -1, -1 };
static int resultfd = -1, mounted = 0, covered = 0, made_base = 0;
static pid_t child = -1;

static int failed(const char *what)
{
	fprintf(stderr, "FAIL: %s: %s\n", what, strerror(errno));
	return -1;
}

static int check(int condition, const char *what)
{
	if (condition)
		return 0;
	fprintf(stderr, "FAIL: %s\n", what);
	return -1;
}

static int wait_readable(int fd, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int r;

	do {
		r = poll(&p, 1, ms);
	} while (r < 0 && errno == EINTR);
	return r;
}

static int read_exact(int fd, void *buf, size_t size)
{
	char *p = buf;
	while (size) {
		ssize_t n;
		int r = wait_readable(fd, 5000);
		if (r <= 0) {
			if (!r)
				errno = ETIMEDOUT;
			return failed("waiting for data");
		}
		n = read(fd, p, size);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n <= 0) {
			if (!n)
				errno = EPIPE;
			return failed("read");
		}
		p += n;
		size -= (size_t)n;
	}
	return 0;
}

static int ctl(unsigned long cmd, struct autofs_dev_ioctl *p, const char *name)
{
	if (ioctl(devfd, cmd, p) < 0)
		return failed(name);
	return 0;
}

static void init_mount_ioctl(struct autofs_dev_ioctl *p)
{
	init_autofs_dev_ioctl(p);
	p->ioctlfd = mountfd;
}

static int start_client(void)
{
	int fds[2];
	char path[sizeof(target) + 4];
	char ready;

	if (pipe2(fds, O_CLOEXEC) < 0)
		return failed("client pipe2");
	child = fork();
	if (child < 0) {
		close(fds[0]);
		close(fds[1]);
		return failed("fork");
	}
	if (!child) {
		struct stat st;
		int result;
		close(fds[0]);
		if (setpgid(0, 0) < 0)
			_exit(120);
		/* Confirm the separate process group before attempting lookup. */
		if (write(fds[1], "S", 1) != 1)
			_exit(121);
		snprintf(path, sizeof(path), "%s/.", target);
		result = stat(path, &st) == 0 ? 0 : errno;
		if (write(fds[1], &result, sizeof(result)) != sizeof(result))
			_exit(122);
		_exit(0);
	}
	close(fds[1]);
	resultfd = fds[0];
	if (read_exact(resultfd, &ready, 1) < 0)
		return -1;
	return check(ready == 'S', "client process group handshake");
}

static int packet(struct autofs_v5_packet *p)
{
	int r;
	if (read_exact(pipefd[0], p, sizeof(*p)) < 0)
		return -1;
	printf("packet: proto=%d type=%d token=%lu pid=%u len=%u name='%.*s'\n",
	       p->hdr.proto_version, p->hdr.type,
	       (unsigned long)p->wait_queue_token, p->pid, p->len,
	       (int)(p->len <= NAME_MAX ? p->len : 0), p->name);
	if (check(p->hdr.proto_version == 5 &&
		  p->hdr.type == autofs_ptype_missing_direct &&
		  p->wait_queue_token != 0 && p->wait_queue_token <= UINT32_MAX &&
		  p->len <= NAME_MAX && p->name[p->len] == '\0' &&
		  p->pid == (uint32_t)child, "invalid direct missing packet") < 0)
		return -1;
	r = wait_readable(resultfd, 200);
	if (r < 0)
		return failed("poll blocked client");
	return check(r == 0, "client returned before wakeup");
}

static int finish_client(int expected)
{
	int result, status;
	pid_t r;
	if (read_exact(resultfd, &result, sizeof(result)) < 0)
		return -1;
	printf("client result: %d (%s)\n", result, result ? strerror(result) : "success");
	close(resultfd);
	resultfd = -1;
	do {
		r = waitpid(child, &status, 0);
	} while (r < 0 && errno == EINTR);
	child = -1;
	if (r < 0)
		return failed("waitpid");
	return check(WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
		     result == expected, "unexpected client result");
}

static int wake(uint32_t token, int error)
{
	struct autofs_dev_ioctl p;
	init_mount_ioctl(&p);
	if (error) {
		p.fail.token = token;
		p.fail.status = -error;
		return ctl(AUTOFS_DEV_IOCTL_FAIL, &p, "FAIL ioctl");
	}
	p.ready.token = token;
	return ctl(AUTOFS_DEV_IOCTL_READY, &p, "READY ioctl");
}

static int run_test(void)
{
	struct autofs_dev_ioctl p, *op;
	struct autofs_v5_packet pkt;
	struct stat st;
	struct statfs sfs;
	char options[128];
	size_t len;
	uint64_t encoded;
	int flags;

	if (statfs("/run", &sfs) < 0)
		return failed("statfs /run");
	if (check((unsigned long)sfs.f_type == TMPFS_MAGIC ||
		  (unsigned long)sfs.f_type == RAMFS_MAGIC,
		  "/run must be tmpfs or ramfs") < 0)
		return -1;
	if (unshare(CLONE_NEWNS) < 0)
		return failed("unshare mount namespace");
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
		return failed("make namespace mounts private");
	if (!mkdtemp(base))
		return failed("mkdtemp /run");
	made_base = 1;
	snprintf(target, sizeof(target), "%s/trigger", base);
	if (mkdir(target, 0700) < 0)
		return failed("mkdir trigger");
	devfd = open("/dev/autofs", O_RDONLY | O_CLOEXEC);
	if (devfd < 0)
		return failed("open /dev/autofs");
	init_autofs_dev_ioctl(&p);
	if (ctl(AUTOFS_DEV_IOCTL_VERSION, &p, "VERSION") < 0)
		return -1;
	printf("device ioctl version: %u.%u\n", p.ver_major, p.ver_minor);
	if (pipe2(pipefd, O_CLOEXEC) < 0)
		return failed("pipe2");
	flags = fcntl(pipefd[0], F_GETFL);
	if (flags < 0 || fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK) < 0)
		return failed("nonblocking pipe read end");
	snprintf(options, sizeof(options), "fd=%d,pgrp=%ld,minproto=5,maxproto=5,direct",
		 pipefd[1], (long)getpgrp());
	printf("autofs mount options: %s\n", options);
	if (mount("systemd-autofs-test", target, "autofs", 0, options) < 0)
		return failed("mount autofs");
	mounted = 1;
	close(pipefd[1]);
	pipefd[1] = -1;
	if (stat(target, &st) < 0)
		return failed("stat autofs");
	/* Linux new_encode_dev(), rather than truncating libc's dev_t. */
	encoded = ((uint64_t)major(st.st_dev) << 8) |
		  (minor(st.st_dev) & 0xffU) |
		  ((uint64_t)(minor(st.st_dev) & ~0xffU) << 12);
	if (check(major(st.st_dev) < (1U << 12) &&
		  minor(st.st_dev) < (1U << 20) && encoded != 0 &&
		  encoded <= UINT32_MAX, "autofs device cannot be encoded") < 0)
		return -1;
	len = sizeof(*op) + strlen(target) + 1;
	op = calloc(1, len);
	if (!op)
		return failed("allocate OPENMOUNT");
	init_autofs_dev_ioctl(op);
	op->size = (uint32_t)len;
	op->openmount.devid = (uint32_t)encoded;
	strcpy(op->path, target);
	if (ctl(AUTOFS_DEV_IOCTL_OPENMOUNT, op, "OPENMOUNT") < 0) {
		free(op);
		return -1;
	}
	mountfd = op->ioctlfd;
	free(op);
	if (check(mountfd >= 0, "OPENMOUNT returned invalid fd") < 0)
		return -1;
	init_mount_ioctl(&p);
	if (ctl(AUTOFS_DEV_IOCTL_PROTOVER, &p, "PROTOVER") < 0)
		return -1;
	printf("protocol: %u", p.protover.version);
	if (check(p.protover.version == 5, "expected protocol 5") < 0)
		return -1;
	init_mount_ioctl(&p);
	if (ctl(AUTOFS_DEV_IOCTL_PROTOSUBVER, &p, "PROTOSUBVER") < 0)
		return -1;
	printf(".%u\n", p.protosubver.sub_version);
	init_mount_ioctl(&p);
	p.timeout.timeout = 30;
	if (ctl(AUTOFS_DEV_IOCTL_TIMEOUT, &p, "TIMEOUT set") < 0)
		return -1;
	printf("previous timeout: %llu seconds\n", (unsigned long long)p.timeout.timeout);
	init_mount_ioctl(&p);
	p.timeout.timeout = 30;
	if (ctl(AUTOFS_DEV_IOCTL_TIMEOUT, &p, "TIMEOUT verify") < 0 ||
	    check(p.timeout.timeout == 30, "TIMEOUT did not retain value") < 0)
		return -1;

	if (start_client() < 0 || packet(&pkt) < 0)
		return -1;
	if (mount("tmpfs", target, "tmpfs", 0, "size=1m") < 0)
		return failed("mount covering tmpfs");
	covered = 1;
	if (wake((uint32_t)pkt.wait_queue_token, 0) < 0 ||
	    finish_client(0) < 0)
		return -1;
	if (umount2(target, 0) < 0)
		return failed("unmount covering tmpfs");
	covered = 0;
	if (start_client() < 0 || packet(&pkt) < 0 ||
	    wake((uint32_t)pkt.wait_queue_token, ENODEV) < 0 ||
	    finish_client(ENODEV) < 0)
		return -1;
	return 0;
}

static int cleanup(void)
{
	int bad = 0, status;
	struct autofs_dev_ioctl p;
	if (mountfd >= 0) {
		init_mount_ioctl(&p);
		if (ctl(AUTOFS_DEV_IOCTL_CATATONIC, &p, "CATATONIC cleanup") < 0)
			bad = 1;
	}
	if (child > 0) {
		kill(child, SIGKILL);
		/* Do not wait forever for a broken guest kernel. */
		if (waitpid(child, &status, WNOHANG) == 0)
			fprintf(stderr, "cleanup: client may remain until namespace exit\n");
	}
	if (resultfd >= 0)
		close(resultfd);
	if (mountfd >= 0)
		close(mountfd);
	if (covered && umount2(target, MNT_DETACH) < 0) {
		failed("detach tmpfs");
		bad = 1;
	}
	if (mounted && umount2(target, 0) < 0) {
		failed("unmount autofs (attempting detach)");
		bad = 1;
		(void)umount2(target, MNT_DETACH);
	}
	if (pipefd[0] >= 0) close(pipefd[0]);
	if (pipefd[1] >= 0) close(pipefd[1]);
	if (devfd >= 0) close(devfd);
	if (made_base) {
		if (rmdir(target) < 0 && errno != ENOENT) {
			failed("rmdir trigger");
			bad = 1;
		}
		if (rmdir(base) < 0) {
			failed("rmdir base");
			bad = 1;
		}
	}
	return bad ? -1 : 0;
}

int main(int argc, char **argv)
{
	int result, cleaned;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc != 2 || strcmp(argv[1], "--i-am-in-a-disposable-guest")) {
		fprintf(stderr, "Refusing to run. Read README.md and explicitly pass "
			"--i-am-in-a-disposable-guest inside a disposable guest.\n");
		return 2;
	}
	result = run_test();
	cleaned = cleanup();
	if (result < 0 || cleaned < 0)
		return 1;
	puts("PASS: direct v5 READY and FAIL; mounts removed");
	return 0;
}
