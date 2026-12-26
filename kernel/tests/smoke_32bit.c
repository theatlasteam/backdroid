#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/reboot.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- 32-bit Binder ABI (BINDER_IPC_32BIT, protocol v7) ---- */
typedef uint32_t binder_size_t;
typedef uint32_t binder_uintptr_t;

#define B_PACK_CHARS(c1, c2, c3, c4) \
	((((c1) << 24)) | (((c2) << 16)) | (((c3) << 8)) | (c4))
#define B_TYPE_LARGE 0x85

enum {
	BINDER_TYPE_BINDER      = B_PACK_CHARS('s', 'b', '*', B_TYPE_LARGE),
	BINDER_TYPE_WEAK_BINDER = B_PACK_CHARS('w', 'b', '*', B_TYPE_LARGE),
	BINDER_TYPE_HANDLE      = B_PACK_CHARS('s', 'h', '*', B_TYPE_LARGE),
	BINDER_TYPE_WEAK_HANDLE = B_PACK_CHARS('w', 'h', '*', B_TYPE_LARGE),
	BINDER_TYPE_FD          = B_PACK_CHARS('f', 'd', '*', B_TYPE_LARGE),
};

#define FLAT_BINDER_FLAG_ACCEPTS_FDS 0x100
#define TF_ACCEPT_FDS 0x10

struct flat_binder_object {
	uint32_t type;
	uint32_t flags;
	union {
		binder_uintptr_t binder;
		uint32_t handle;
	};
	binder_uintptr_t cookie;
};

struct binder_write_read {
	binder_size_t    write_size;
	binder_size_t    write_consumed;
	binder_uintptr_t write_buffer;
	binder_size_t    read_size;
	binder_size_t    read_consumed;
	binder_uintptr_t read_buffer;
};

struct binder_version {
	int32_t protocol_version;
};

struct binder_transaction_data {
	union {
		uint32_t handle;
		binder_uintptr_t ptr;
	} target;
	binder_uintptr_t cookie;
	uint32_t code;
	uint32_t flags;
	pid_t sender_pid;
	uid_t sender_euid;
	binder_size_t data_size;
	binder_size_t offsets_size;
	union {
		struct {
			binder_uintptr_t buffer;
			binder_uintptr_t offsets;
		} ptr;
		uint8_t buf[8];
	} data;
};

#define BINDER_WRITE_READ      _IOWR('b', 1, struct binder_write_read)
#define BINDER_SET_MAX_THREADS _IOW('b', 5, uint32_t)
#define BINDER_SET_CONTEXT_MGR _IOW('b', 7, int32_t)
#define BINDER_THREAD_EXIT     _IOW('b', 8, int32_t)
#define BINDER_VERSION         _IOWR('b', 9, struct binder_version)

#define BR_ERROR                _IOR('r', 0, int32_t)
#define BR_OK                   _IO('r', 1)
#define BR_TRANSACTION          _IOR('r', 2, struct binder_transaction_data)
#define BR_REPLY                _IOR('r', 3, struct binder_transaction_data)
#define BR_DEAD_REPLY           _IO('r', 5)
#define BR_TRANSACTION_COMPLETE _IO('r', 6)
#define BR_INCREFS              _IOR('r', 7, uint32_t[2])
#define BR_ACQUIRE              _IOR('r', 8, uint32_t[2])
#define BR_RELEASE              _IOR('r', 9, uint32_t[2])
#define BR_DECREFS              _IOR('r', 10, uint32_t[2])
#define BR_NOOP                 _IO('r', 12)
#define BR_SPAWN_LOOPER         _IO('r', 13)
#define BR_FAILED_REPLY         _IO('r', 17)

#define BC_TRANSACTION  _IOW('c', 0, struct binder_transaction_data)
#define BC_REPLY        _IOW('c', 1, struct binder_transaction_data)
#define BC_FREE_BUFFER  _IOW('c', 3, binder_uintptr_t)
#define BC_ENTER_LOOPER _IO('c', 12)
#define BC_EXIT_LOOPER  _IO('c', 13)

/* ---- Ashmem ABI ---- */
#define __ASHMEMIOC 0x77
#define ASHMEM_NAME_LEN 256
#define ASHMEM_NOT_PURGED 0
#define ASHMEM_IS_UNPINNED 0
#define ASHMEM_IS_PINNED 1

struct ashmem_pin {
	uint32_t offset;
	uint32_t len;
};

#define ASHMEM_SET_NAME       _IOW(__ASHMEMIOC, 1, char[ASHMEM_NAME_LEN])
#define ASHMEM_GET_NAME       _IOR(__ASHMEMIOC, 2, char[ASHMEM_NAME_LEN])
#define ASHMEM_SET_SIZE       _IOW(__ASHMEMIOC, 3, size_t)
#define ASHMEM_GET_SIZE       _IO(__ASHMEMIOC, 4)
#define ASHMEM_PIN            _IOW(__ASHMEMIOC, 7, struct ashmem_pin)
#define ASHMEM_UNPIN          _IOW(__ASHMEMIOC, 8, struct ashmem_pin)
#define ASHMEM_GET_PIN_STATUS _IO(__ASHMEMIOC, 9)

/* ---- Android Logger ABI (KitKat liblog.so) ---- */
struct logger_entry {
	uint16_t len;
	uint16_t __pad;
	int32_t  pid;
	int32_t  tid;
	int32_t  sec;
	int32_t  nsec;
	char     msg[0];
};

struct logger_entry_v2 {
	uint16_t len;
	uint16_t hdr_size;
	int32_t  pid;
	int32_t  tid;
	int32_t  sec;
	int32_t  nsec;
	uint32_t euid;
	char     msg[0];
};

#define __LOGGERIO 0xAE
#define LOGGER_GET_LOG_BUF_SIZE   _IO(__LOGGERIO, 1)
#define LOGGER_GET_LOG_LEN        _IO(__LOGGERIO, 2)
#define LOGGER_GET_NEXT_ENTRY_LEN _IO(__LOGGERIO, 3)
#define LOGGER_FLUSH_LOG          _IO(__LOGGERIO, 4)
#define LOGGER_GET_VERSION        _IO(__LOGGERIO, 5)
#define LOGGER_SET_VERSION        _IO(__LOGGERIO, 6)

/* ---- Android Alarm ABI (KitKat Bionic uses 32-bit timespec = 8 bytes) ---- */
struct android_timespec32 {
	int32_t tv_sec;
	int32_t tv_nsec;
};
enum android_alarm_type {
	ANDROID_ALARM_RTC_WAKEUP,
	ANDROID_ALARM_RTC,
	ANDROID_ALARM_ELAPSED_REALTIME_WAKEUP,
	ANDROID_ALARM_ELAPSED_REALTIME,
	ANDROID_ALARM_SYSTEMTIME,
};
#define ALARM_IOW(c, type, size) _IOW('a', (c) | ((type) << 4), size)
#define ANDROID_ALARM_GET_TIME(type) ALARM_IOW(4, type, struct android_timespec32)

/* ---- Helper ---- */
static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
	if (!(cond)) { \
		printf("[FAIL] " fmt "\n", ##__VA_ARGS__); \
		g_failures++; \
	} else { \
		printf("[PASS] " fmt "\n", ##__VA_ARGS__); \
	} \
	fflush(stdout); \
} while (0)

static int binder_write_read_call(int fd, void *wbuf, size_t wlen,
				  void *rbuf, size_t rlen,
				  size_t *rconsumed_out)
{
	struct binder_write_read bwr;
	int ret;

	memset(&bwr, 0, sizeof(bwr));
	bwr.write_buffer = (binder_uintptr_t)(uintptr_t)wbuf;
	bwr.write_size = wlen;
	bwr.read_buffer = (binder_uintptr_t)(uintptr_t)rbuf;
	bwr.read_size = rlen;

	do {
		ret = ioctl(fd, BINDER_WRITE_READ, &bwr);
	} while (ret < 0 && errno == EINTR);

	if (rconsumed_out)
		*rconsumed_out = bwr.read_consumed;
	return ret;
}

static int test_arch_and_structs(void)
{
	struct utsname u;
	int rc;

	printf("\n=== Test 1: Architecture & ABI Sizes ===\n");
	CHECK(sizeof(void *) == 4, "sizeof(void*) == %zu (expected 4)", sizeof(void *));
	CHECK(sizeof(struct android_timespec32) == 8,
	      "sizeof(struct android_timespec32) == %zu (expected 8; host-libc timespec=%zu)",
	      sizeof(struct android_timespec32), sizeof(struct timespec));
	CHECK(sizeof(struct flat_binder_object) == 16,
	      "sizeof(flat_binder_object) == %zu (expected 16)", sizeof(struct flat_binder_object));
	CHECK(sizeof(struct binder_write_read) == 24,
	      "sizeof(binder_write_read) == %zu (expected 24)", sizeof(struct binder_write_read));
	CHECK(sizeof(struct binder_transaction_data) == 40,
	      "sizeof(binder_transaction_data) == %zu (expected 40)", sizeof(struct binder_transaction_data));

	rc = uname(&u);
	CHECK(rc == 0 && strcmp(u.machine, "aarch64") == 0,
	      "uname -m == '%s' (release=%s)", rc == 0 ? u.machine : "err",
	      rc == 0 ? u.release : "err");
	return 0;
}

static int test_binder(void)
{
	int fd, ready_pipe[2];
	struct binder_version ver = { 0 };
	void *mapped;
	pid_t pid;
	const char *req_str = "HELLO_BACKDROID_32ON64";
	const char *rep_str = "REPLY_OK_BACKDROID";

	printf("\n=== Test 2: Binder 32-bit IPC on ARM64 ===\n");
	fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
	CHECK(fd >= 0, "open(/dev/binder) fd=%d errno=%d", fd, fd < 0 ? errno : 0);
	if (fd < 0)
		return -1;

	CHECK(ioctl(fd, BINDER_VERSION, &ver) == 0 && ver.protocol_version == 7,
	      "BINDER_VERSION protocol_version=%d (expected 7)", ver.protocol_version);

	mapped = mmap(NULL, 128 * 1024, PROT_READ, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
	CHECK(mapped != MAP_FAILED, "binder mmap(128K) addr=%p", mapped);
	if (mapped == MAP_FAILED) {
		close(fd);
		return -1;
	}

	CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0,
	      "BINDER_SET_CONTEXT_MGR ok");

	if (pipe(ready_pipe) != 0) {
		CHECK(0, "pipe() failed");
		munmap(mapped, 128 * 1024);
		close(fd);
		return -1;
	}

	pid = fork();
	if (pid == 0) {
		/* ---- Child (client) ---- */
		uint8_t payload[64];
		uint32_t offsets[1];
		struct flat_binder_object *fbo;
		struct {
			uint32_t cmd;
			struct binder_transaction_data tr;
		} __attribute__((packed)) wmsg;
		uint8_t rbuf[256];
		size_t rconsumed = 0, pos = 0;
		char ready = 0;
		int cfd, got_reply = 0, got_complete = 0;
		void *cmapped;

		close(ready_pipe[1]);
		if (read(ready_pipe[0], &ready, 1) != 1)
			_exit(10);
		close(ready_pipe[0]);

		/* Close parent's binder fd & unmap before opening fresh */
		munmap(mapped, 128 * 1024);
		close(fd);

		cfd = open("/dev/binder", O_RDWR | O_CLOEXEC);
		if (cfd < 0)
			_exit(11);
		cmapped = mmap(NULL, 128 * 1024, PROT_READ,
			       MAP_PRIVATE | MAP_NORESERVE, cfd, 0);
		if (cmapped == MAP_FAILED)
			_exit(12);

		memset(payload, 0, sizeof(payload));
		strcpy((char *)payload, req_str);
		/* Place flat_binder_object at 4-byte aligned offset 28 */
		offsets[0] = 28;
		fbo = (struct flat_binder_object *)(payload + offsets[0]);
		fbo->type = BINDER_TYPE_BINDER;
		fbo->flags = 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS;
		fbo->binder = 0xCAFEBABEU;
		fbo->cookie = 0xDEADBEEFU;

		memset(&wmsg, 0, sizeof(wmsg));
		wmsg.cmd = BC_TRANSACTION;
		wmsg.tr.target.handle = 0; /* context manager */
		wmsg.tr.code = 0x1234;
		wmsg.tr.flags = TF_ACCEPT_FDS;
		wmsg.tr.data_size = 28 + sizeof(*fbo);
		wmsg.tr.offsets_size = sizeof(offsets);
		wmsg.tr.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)payload;
		wmsg.tr.data.ptr.offsets = (binder_uintptr_t)(uintptr_t)offsets;

		if (binder_write_read_call(cfd, &wmsg, sizeof(wmsg),
					   rbuf, sizeof(rbuf), &rconsumed) < 0)
			_exit(13);

		while (!(got_reply && got_complete)) {
			if (pos >= rconsumed) {
				pos = 0;
				if (binder_write_read_call(cfd, NULL, 0,
							   rbuf, sizeof(rbuf),
							   &rconsumed) < 0)
					_exit(14);
			}
			while (pos + 4 <= rconsumed) {
				uint32_t rcmd;
				memcpy(&rcmd, rbuf + pos, 4);
				pos += 4;
				if (rcmd == BR_NOOP) {
					continue;
				} else if (rcmd == BR_TRANSACTION_COMPLETE) {
					got_complete = 1;
				} else if (rcmd == BR_REPLY) {
					struct binder_transaction_data rtr;
					const uint8_t *rdata;
					const uint32_t *roff;
					const struct flat_binder_object *rfbo;
					struct {
						uint32_t cmd;
						binder_uintptr_t ptr;
					} __attribute__((packed)) fmsg;

					if (pos + sizeof(rtr) > rconsumed)
						_exit(15);
					memcpy(&rtr, rbuf + pos, sizeof(rtr));
					pos += sizeof(rtr);

					rdata = (const uint8_t *)(uintptr_t)rtr.data.ptr.buffer;
					roff = (const uint32_t *)(uintptr_t)rtr.data.ptr.offsets;
					if (rtr.data_size != 24 + sizeof(*rfbo) ||
					    rtr.offsets_size != 4)
						_exit(16);
					if (strcmp((const char *)rdata, rep_str) != 0)
						_exit(17);
					rfbo = (const struct flat_binder_object *)(rdata + roff[0]);
					if (rfbo->type != BINDER_TYPE_HANDLE ||
					    rfbo->handle == 0)
						_exit(18);
					printf("[PASS] client BR_REPLY str='%s' handle=%u\n",
					       (const char *)rdata, rfbo->handle);
					fflush(stdout);

					fmsg.cmd = BC_FREE_BUFFER;
					fmsg.ptr = rtr.data.ptr.buffer;
					binder_write_read_call(cfd, &fmsg, sizeof(fmsg),
							       NULL, 0, NULL);
					got_reply = 1;
				} else if (rcmd == BR_DEAD_REPLY || rcmd == BR_FAILED_REPLY) {
					_exit(19);
				} else if (rcmd == BR_INCREFS || rcmd == BR_ACQUIRE ||
					   rcmd == BR_RELEASE || rcmd == BR_DECREFS) {
					pos += 8;
				}
			}
		}

		munmap(cmapped, 128 * 1024);
		close(cfd);
		_exit(0);
	}

	/* ---- Parent (server / context manager) ---- */
	close(ready_pipe[0]);
	{
		uint32_t enter = BC_ENTER_LOOPER;
		uint8_t rbuf[256];
		size_t rconsumed = 0, pos = 0;
		int got_tx = 0, status = -1;
		char ready = 1;

		CHECK(binder_write_read_call(fd, &enter, sizeof(enter),
					     NULL, 0, NULL) == 0,
		      "server BC_ENTER_LOOPER");
		if (write(ready_pipe[1], &ready, 1) != 1)
			CHECK(0, "ready_pipe write failed");
		close(ready_pipe[1]);

		while (!got_tx) {
			if (pos >= rconsumed) {
				pos = 0;
				if (binder_write_read_call(fd, NULL, 0,
							   rbuf, sizeof(rbuf),
							   &rconsumed) < 0) {
					CHECK(0, "server read failed errno=%d", errno);
					break;
				}
			}
			while (pos + 4 <= rconsumed) {
				uint32_t rcmd;
				memcpy(&rcmd, rbuf + pos, 4);
				pos += 4;
				if (rcmd == BR_NOOP || rcmd == BR_SPAWN_LOOPER) {
					continue;
				} else if (rcmd == BR_INCREFS || rcmd == BR_ACQUIRE ||
					   rcmd == BR_RELEASE || rcmd == BR_DECREFS) {
					pos += 8;
				} else if (rcmd == BR_TRANSACTION) {
					struct binder_transaction_data tr;
					const uint8_t *data;
					const uint32_t *off;
					const struct flat_binder_object *fbo;
					uint8_t reply_payload[64];
					uint32_t reply_off[1];
					struct flat_binder_object *rfbo;
					struct {
						uint32_t free_cmd;
						binder_uintptr_t free_ptr;
						uint32_t rep_cmd;
						struct binder_transaction_data rep_tr;
					} __attribute__((packed)) reply_msg;

					memcpy(&tr, rbuf + pos, sizeof(tr));
					pos += sizeof(tr);
					data = (const uint8_t *)(uintptr_t)tr.data.ptr.buffer;
					off = (const uint32_t *)(uintptr_t)tr.data.ptr.offsets;
					fbo = (const struct flat_binder_object *)(data + off[0]);

					CHECK(tr.code == 0x1234 && tr.sender_pid == pid,
					      "server BR_TRANSACTION code=0x%x sender_pid=%d (expected %d)",
					      tr.code, tr.sender_pid, pid);
					CHECK(tr.data_size == 28 + sizeof(*fbo) && tr.offsets_size == 4,
					      "server tx sizes data=%u offsets=%u",
					      tr.data_size, tr.offsets_size);
					CHECK(strcmp((const char *)data, req_str) == 0,
					      "server tx payload='%s'", (const char *)data);
					CHECK(fbo->type == BINDER_TYPE_HANDLE && fbo->handle != 0,
					      "server tx flat_binder_object type=0x%x handle=%u",
					      fbo->type, fbo->handle);

					memset(reply_payload, 0, sizeof(reply_payload));
					strcpy((char *)reply_payload, rep_str);
					reply_off[0] = 24;
					rfbo = (struct flat_binder_object *)(reply_payload + reply_off[0]);
					rfbo->type = BINDER_TYPE_BINDER;
					rfbo->flags = 0x7f | FLAT_BINDER_FLAG_ACCEPTS_FDS;
					rfbo->binder = 0x11223344U;
					rfbo->cookie = 0x55667788U;

					memset(&reply_msg, 0, sizeof(reply_msg));
					reply_msg.free_cmd = BC_FREE_BUFFER;
					reply_msg.free_ptr = tr.data.ptr.buffer;
					reply_msg.rep_cmd = BC_REPLY;
					reply_msg.rep_tr.code = 0;
					reply_msg.rep_tr.flags = TF_ACCEPT_FDS;
					reply_msg.rep_tr.data_size = 24 + sizeof(*rfbo);
					reply_msg.rep_tr.offsets_size = sizeof(reply_off);
					reply_msg.rep_tr.data.ptr.buffer = (binder_uintptr_t)(uintptr_t)reply_payload;
					reply_msg.rep_tr.data.ptr.offsets = (binder_uintptr_t)(uintptr_t)reply_off;

					CHECK(binder_write_read_call(fd, &reply_msg, sizeof(reply_msg),
								     rbuf, sizeof(rbuf), &rconsumed) == 0,
					      "server BC_REPLY sent");
					got_tx = 1;
					break;
				}
			}
		}

		waitpid(pid, &status, 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		      "binder child exit status=%d",
		      WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	}

	munmap(mapped, 128 * 1024);
	close(fd);
	return 0;
}

static int test_ashmem(void)
{
	int fd;
	void *p;
	struct ashmem_pin pin = { .offset = 0, .len = 4096 };
	char name[ASHMEM_NAME_LEN] = "backdroid-smoke";
	int sz, st;

	printf("\n=== Test 3: Ashmem ===\n");
	fd = open("/dev/ashmem", O_RDWR);
	CHECK(fd >= 0, "open(/dev/ashmem) fd=%d", fd);
	if (fd < 0)
		return -1;

	CHECK(ioctl(fd, ASHMEM_SET_NAME, name) == 0, "ASHMEM_SET_NAME");
	CHECK(ioctl(fd, ASHMEM_SET_SIZE, (size_t)4096) == 0, "ASHMEM_SET_SIZE(4096)");
	sz = ioctl(fd, ASHMEM_GET_SIZE);
	CHECK(sz == 4096, "ASHMEM_GET_SIZE == %d", sz);

	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(p != MAP_FAILED, "ashmem mmap addr=%p", p);
	if (p != MAP_FAILED) {
		strcpy((char *)p, "ASHMEM_PATTERN_OK");
		CHECK(ioctl(fd, ASHMEM_UNPIN, &pin) == 0, "ASHMEM_UNPIN");
		st = ioctl(fd, ASHMEM_GET_PIN_STATUS, &pin);
		CHECK(st == ASHMEM_IS_UNPINNED, "ASHMEM_GET_PIN_STATUS after UNPIN == %d", st);
		st = ioctl(fd, ASHMEM_PIN, &pin);
		CHECK(st == ASHMEM_NOT_PURGED, "ASHMEM_PIN == %d (NOT_PURGED)", st);
		st = ioctl(fd, ASHMEM_GET_PIN_STATUS, &pin);
		CHECK(st == ASHMEM_IS_PINNED, "ASHMEM_GET_PIN_STATUS after PIN == %d", st);
		CHECK(strcmp((char *)p, "ASHMEM_PATTERN_OK") == 0, "ashmem readback='%s'", (char *)p);
		munmap(p, 4096);
	}
	close(fd);
	return 0;
}

static int test_logger(void)
{
	static const char *const devs[] = {
		"/dev/log/main", "/dev/log/events", "/dev/log/radio", "/dev/log/system"
	};
	struct stat sb;
	int i, wfd, rfd, rfd2;
	int buf_size, next_len, ver2 = 2;
	uint8_t prio = 4; /* ANDROID_LOG_INFO */
	const char tag[] = "BackDroid";
	const char msg[] = "smoke_32bit writev ok";
	struct iovec iov[3];
	ssize_t n;
	uint8_t buf[5120];
	struct logger_entry *e;
	struct logger_entry_v2 *e2;

	printf("\n=== Test 4: Android Logger (writev + compat ioctls) ===\n");
	for (i = 0; i < 4; i++) {
		CHECK(stat(devs[i], &sb) == 0 && S_ISCHR(sb.st_mode),
		      "device node %s exists (chr)", devs[i]);
	}

	rfd = open("/dev/log/main", O_RDONLY | O_NONBLOCK);
	rfd2 = open("/dev/log/main", O_RDONLY | O_NONBLOCK);
	wfd = open("/dev/log/main", O_WRONLY);
	CHECK(rfd >= 0 && rfd2 >= 0 && wfd >= 0,
	      "open /dev/log/main rfd=%d rfd2=%d wfd=%d", rfd, rfd2, wfd);
	if (rfd < 0 || rfd2 < 0 || wfd < 0)
		return -1;

	buf_size = ioctl(rfd, LOGGER_GET_LOG_BUF_SIZE);
	CHECK(buf_size >= 64 * 1024, "LOGGER_GET_LOG_BUF_SIZE == %d", buf_size);

	CHECK(ioctl(rfd2, LOGGER_SET_VERSION, &ver2) == 0, "LOGGER_SET_VERSION(2)");
	CHECK(ioctl(rfd2, LOGGER_GET_VERSION) == 2, "LOGGER_GET_VERSION == 2");

	/* Exact KitKat liblog.so writev() wire format: [prio(1)][tag\0][msg\0] */
	iov[0].iov_base = &prio;
	iov[0].iov_len = 1;
	iov[1].iov_base = (void *)tag;
	iov[1].iov_len = sizeof(tag);
	iov[2].iov_base = (void *)msg;
	iov[2].iov_len = sizeof(msg);

	n = writev(wfd, iov, 3);
	CHECK(n == (ssize_t)(1 + sizeof(tag) + sizeof(msg)),
	      "writev(/dev/log/main) returned %zd (expected %zu)",
	      n, 1 + sizeof(tag) + sizeof(msg));

	next_len = ioctl(rfd, LOGGER_GET_NEXT_ENTRY_LEN);
	CHECK(next_len == (int)(1 + sizeof(tag) + sizeof(msg)),
	      "LOGGER_GET_NEXT_ENTRY_LEN == %d (expected %zu)",
	      next_len, 1 + sizeof(tag) + sizeof(msg));

	CHECK(ioctl(rfd, LOGGER_GET_LOG_LEN) >= next_len,
	      "LOGGER_GET_LOG_LEN == %d", ioctl(rfd, LOGGER_GET_LOG_LEN));

	memset(buf, 0, sizeof(buf));
	n = read(rfd, buf, sizeof(buf));
	e = (struct logger_entry *)buf;
	CHECK(n == (ssize_t)(sizeof(*e) + 1 + sizeof(tag) + sizeof(msg)),
	      "read v1 len=%zd (payload=%u pid=%d sec=%d)", n, e->len, e->pid, e->sec);
	if (n >= (ssize_t)(sizeof(*e) + 1 + sizeof(tag) + sizeof(msg))) {
		CHECK(e->msg[0] == 4 &&
		      strcmp(e->msg + 1, tag) == 0 &&
		      strcmp(e->msg + 1 + sizeof(tag), msg) == 0,
		      "v1 entry prio=%d tag='%s' msg='%s'",
		      (unsigned char)e->msg[0], e->msg + 1,
		      e->msg + 1 + sizeof(tag));
	}

	memset(buf, 0, sizeof(buf));
	n = read(rfd2, buf, sizeof(buf));
	e2 = (struct logger_entry_v2 *)buf;
	CHECK(n == (ssize_t)(sizeof(*e2) + 1 + sizeof(tag) + sizeof(msg)) &&
	      e2->hdr_size == sizeof(*e2),
	      "read v2 len=%zd hdr_size=%u euid=%u", n, e2->hdr_size, e2->euid);

	CHECK(ioctl(wfd, LOGGER_FLUSH_LOG) == 0, "LOGGER_FLUSH_LOG");
	CHECK(ioctl(rfd, LOGGER_GET_NEXT_ENTRY_LEN) == 0,
	      "after flush LOGGER_GET_NEXT_ENTRY_LEN == 0");

	close(rfd);
	close(rfd2);
	close(wfd);
	return 0;
}

static int test_alarm(void)
{
	int fd;
	struct android_timespec32 ts_boot = { 0 }, ts_rtc = { 0 };

	printf("\n=== Test 5: Android Alarm (compat timespec) ===\n");
	fd = open("/dev/alarm", O_RDWR);
	CHECK(fd >= 0, "open(/dev/alarm) fd=%d", fd);
	if (fd < 0)
		return -1;

	CHECK(ioctl(fd, ANDROID_ALARM_GET_TIME(ANDROID_ALARM_ELAPSED_REALTIME), &ts_boot) == 0 &&
	      (ts_boot.tv_sec > 0 || ts_boot.tv_nsec > 0) && ts_boot.tv_sec < 3600,
	      "ELAPSED_REALTIME=%d.%09d", ts_boot.tv_sec, ts_boot.tv_nsec);

	CHECK(ioctl(fd, ANDROID_ALARM_GET_TIME(ANDROID_ALARM_RTC), &ts_rtc) == 0 &&
	      (ts_rtc.tv_sec > 0 || ts_rtc.tv_nsec > 0),
	      "RTC=%d.%09d", ts_rtc.tv_sec, ts_rtc.tv_nsec);

	close(fd);
	return 0;
}

static uint32_t pack_rgb(const struct fb_var_screeninfo *v,
			 uint8_t r, uint8_t g, uint8_t b)
{
	uint32_t px = 0;

	px |= ((uint32_t)r << v->red.offset);
	px |= ((uint32_t)g << v->green.offset);
	px |= ((uint32_t)b << v->blue.offset);
	if (v->transp.length > 0)
		px |= (0xFFU << v->transp.offset);
	return px;
}

static int test_fbdev(void)
{
	int fd;
	struct fb_var_screeninfo vinfo;
	struct fb_fix_screeninfo finfo;
	uint8_t *fbmem;
	uint32_t x, y;
	uint32_t c_red, c_green, c_blue, c_cyan, c_magenta, c_yellow;
	uint32_t *row;

	printf("\n=== Test 6: Framebuffer (/dev/fb0) compat ioctls + mmap + flush ===\n");
	fd = open("/dev/fb0", O_RDWR);
	CHECK(fd >= 0, "open(/dev/fb0) fd=%d", fd);
	if (fd < 0)
		return -1;

	memset(&vinfo, 0, sizeof(vinfo));
	memset(&finfo, 0, sizeof(finfo));
	CHECK(ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) == 0, "FBIOGET_VSCREENINFO");
	CHECK(ioctl(fd, FBIOGET_FSCREENINFO, &finfo) == 0, "FBIOGET_FSCREENINFO");

	printf("[INFO] fb0 id='%s' xres=%u yres=%u xres_virtual=%u yres_virtual=%u bpp=%u line_length=%u smem_len=%u\n",
	       finfo.id, vinfo.xres, vinfo.yres, vinfo.xres_virtual,
	       vinfo.yres_virtual, vinfo.bits_per_pixel, finfo.line_length,
	       finfo.smem_len);
	printf("[INFO] fb0 R=%u/%u G=%u/%u B=%u/%u A=%u/%u\n",
	       vinfo.red.offset, vinfo.red.length,
	       vinfo.green.offset, vinfo.green.length,
	       vinfo.blue.offset, vinfo.blue.length,
	       vinfo.transp.offset, vinfo.transp.length);
	fflush(stdout);

	CHECK(vinfo.xres == 720 && vinfo.yres == 1440,
	      "fb0 resolution %ux%u (expected 720x1440)", vinfo.xres, vinfo.yres);
	CHECK(vinfo.yres_virtual >= 1440 && vinfo.bits_per_pixel == 32,
	      "fb0 yres_virtual=%u (>=1440) bpp=%u (expected 32)",
	      vinfo.yres_virtual, vinfo.bits_per_pixel);
	CHECK(finfo.smem_len > 0 &&
	      finfo.smem_len >= (uint32_t)(finfo.line_length * vinfo.yres_virtual),
	      "fb0 smem_len=%u (>= %u)",
	      finfo.smem_len, finfo.line_length * vinfo.yres_virtual);

	fbmem = mmap(NULL, finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(fbmem != MAP_FAILED, "fb0 mmap(%u) addr=%p errno=%d",
	      finfo.smem_len, fbmem, fbmem == MAP_FAILED ? errno : 0);
	if (fbmem == MAP_FAILED) {
		close(fd);
		return -1;
	}

	c_red = pack_rgb(&vinfo, 255, 0, 0);
	c_green = pack_rgb(&vinfo, 0, 255, 0);
	c_blue = pack_rgb(&vinfo, 0, 0, 255);
	c_cyan = pack_rgb(&vinfo, 0, 255, 255);
	c_magenta = pack_rgb(&vinfo, 255, 0, 255);
	c_yellow = pack_rgb(&vinfo, 255, 255, 0);

	/* Page 1 (yoffset=0): crisp Red / Green / Blue vertical bars */
	for (y = 0; y < vinfo.yres; y++) {
		row = (uint32_t *)(fbmem + y * finfo.line_length);
		for (x = 0; x < vinfo.xres; x++) {
			if (x < vinfo.xres / 3)
				row[x] = c_red;
			else if (x < (vinfo.xres * 2) / 3)
				row[x] = c_green;
			else
				row[x] = c_blue;
		}
	}

	/* Verify mmap readback on page 1 */
	row = (uint32_t *)(fbmem + (vinfo.yres / 2) * finfo.line_length);
	CHECK(row[120] == c_red && row[360] == c_green && row[600] == c_blue,
	      "fb0 page1 mmap readback R=0x%08x G=0x%08x B=0x%08x",
	      row[120], row[360], row[600]);

	if (vinfo.yres_virtual >= 2 * vinfo.yres) {
		/* Page 2 (yoffset=yres): distinct Cyan / Magenta / Yellow bars */
		for (y = vinfo.yres; y < 2 * vinfo.yres; y++) {
			row = (uint32_t *)(fbmem + y * finfo.line_length);
			for (x = 0; x < vinfo.xres; x++) {
				if (x < vinfo.xres / 3)
					row[x] = c_cyan;
				else if (x < (vinfo.xres * 2) / 3)
					row[x] = c_magenta;
				else
					row[x] = c_yellow;
			}
		}

		vinfo.xoffset = 0;
		vinfo.yoffset = vinfo.yres;
		CHECK(ioctl(fd, FBIOPAN_DISPLAY, &vinfo) == 0,
		      "FBIOPAN_DISPLAY yoffset=%u (page 2)", vinfo.yoffset);
		printf("[INFO] FB_PAGE2_READY\n");
		fflush(stdout);
		sleep(2);
	} else {
		printf("[INFO] yres_virtual=%u < %u (single-buffered)\n",
		       vinfo.yres_virtual, 2 * vinfo.yres);
	}

	/* Flip back to page 1 (yoffset=0) for RGB bars screendump */
	vinfo.xoffset = 0;
	vinfo.yoffset = 0;
	CHECK(ioctl(fd, FBIOPAN_DISPLAY, &vinfo) == 0,
	      "FBIOPAN_DISPLAY yoffset=0 (page 1)");
	printf("[INFO] FB_BARS_READY\n");
	fflush(stdout);
	sleep(3);

	CHECK(munmap(fbmem, finfo.smem_len) == 0, "fb0 munmap");
	close(fd);
	return 0;
}

int main(void)
{
	mkdir("/proc", 0555);
	mkdir("/sys", 0555);
	mkdir("/dev", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

	printf("\n========================================\n");
	printf("BackDroid 32-bit ARMv7 Smoke Test (4.9)\n");
	printf("========================================\n");
	fflush(stdout);

	test_arch_and_structs();
	test_binder();
	test_ashmem();
	test_logger();
	test_alarm();
	test_fbdev();

	printf("\n========================================\n");
	if (g_failures == 0)
		printf("RESULT: ALL_SMOKE_TESTS_PASS (0 failures)\n");
	else
		printf("RESULT: SMOKE_TESTS_FAIL (%d failures)\n", g_failures);
	printf("========================================\n");
	fflush(stdout);

	sync();
	reboot(LINUX_REBOOT_CMD_POWER_OFF);
	return g_failures ? 1 : 0;
}
