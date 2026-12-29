#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

#include "spatial_ipc.h"

static _Atomic uint64_t ipc_surface_origin = 0;
static _Atomic uint64_t ipc_connect_gen = 0;

uint64_t spatial_ipc_connect_gen(void)
{
	return atomic_load(&ipc_connect_gen);
}

void spatial_ipc_set_surface_origin(int x, int y)
{
	uint64_t packed = ((uint64_t)(uint32_t)x << 32) | (uint64_t)(uint32_t)y;
	atomic_store(&ipc_surface_origin, packed);
}

void spatial_ipc_get_surface_origin(int *x, int *y)
{
	uint64_t packed = atomic_load(&ipc_surface_origin);
	if (x)
		*x = (int)(int32_t)(uint32_t)(packed >> 32);
	if (y)
		*y = (int)(int32_t)(uint32_t)(packed & 0xffffffffU);
}

#if (defined(_WIN32) && !defined(__EMSCRIPTEN__)) || defined(__ANDROID__)
static char *dup_cstr(const char *src)
{
	if (!src)
		return NULL;
	size_t len = strlen(src);
	char *copy = malloc(len + 1);
	if (!copy)
		return NULL;
	memcpy(copy, src, len + 1);
	return copy;
}
#endif

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <SDL.h>
#include <SDL_syswm.h>

#include "gfx/private.h"
#include "xsystem4.h"

#define SPATIAL_IPC_DEFAULT_PORT 18767
#define SPATIAL_IPC_RECONNECT_MS 1500
#define SPATIAL_IPC_CONNECT_TIMEOUT_MS 250
#define SPATIAL_IPC_SEND_TIMEOUT_MS 500
#define SPATIAL_IPC_SHUTDOWN_JOIN_MS 2000

static CRITICAL_SECTION ipc_lock;
static CONDITION_VARIABLE ipc_cond;
static bool ipc_lock_initialized;
static bool ipc_started;
static bool ipc_shutting_down;
static bool ipc_atexit_registered;
static HANDLE ipc_thread;
static SOCKET ipc_sock = INVALID_SOCKET;
static char *ipc_pending_line;
static char *ipc_last_frame;
static int ipc_port = SPATIAL_IPC_DEFAULT_PORT;
static volatile LONG64 ipc_seq;

static uint64_t now_ms(void)
{
	return (uint64_t)GetTickCount64();
}

static int resolve_ipc_port(void)
{
	int port = SPATIAL_IPC_DEFAULT_PORT;
	if (config.spatial_port > 0 && config.spatial_port <= 65535)
		port = config.spatial_port;

	const char *env = getenv("XSYS4_SPATIAL_PORT");
	if (env && *env) {
		char *end = NULL;
		long v = strtol(env, &end, 10);
		if (end && *end == '\0' && v > 0 && v <= 65535)
			port = (int)v;
	}
	return port;
}

uint64_t spatial_ipc_next_seq(void)
{
	return (uint64_t)InterlockedIncrement64(&ipc_seq);
}

int spatial_ipc_pid(void)
{
	return (int)GetCurrentProcessId();
}

uint64_t spatial_ipc_hwnd(void)
{
	if (!sdl.window)
		return 0;
	SDL_SysWMinfo wmInfo;
	SDL_VERSION(&wmInfo.version);
	if (!SDL_GetWindowWMInfo(sdl.window, &wmInfo))
		return 0;
	return (uint64_t)(uintptr_t)wmInfo.info.win.window;
}

static char *make_clear_line(void)
{
	char buf[128];
	unsigned long long seq = (unsigned long long)spatial_ipc_next_seq();
	int n = snprintf(buf, sizeof(buf),
		"{\"v\":1,\"type\":\"clear\",\"pid\":%lu,\"seq\":%llu}\n",
		(unsigned long)GetCurrentProcessId(), seq);
	if (n <= 0 || (size_t)n >= sizeof(buf))
		return NULL;
	char *line = malloc((size_t)n + 1);
	if (!line)
		return NULL;
	memcpy(line, buf, (size_t)n + 1);
	return line;
}

static SOCKET connect_to_server(int port, int timeout_ms)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return INVALID_SOCKET;

	BOOL nodelay = TRUE;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));

	u_long nonblock = 1;
	ioctlsocket(s, FIONBIO, &nonblock);

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((u_short)port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int r = connect(s, (struct sockaddr *)&addr, sizeof(addr));
	if (r != 0) {
		int err = WSAGetLastError();
		if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
			closesocket(s);
			return INVALID_SOCKET;
		}
		fd_set wfds;
		FD_ZERO(&wfds);
		FD_SET(s, &wfds);
		struct timeval tv;
		tv.tv_sec = timeout_ms / 1000;
		tv.tv_usec = (timeout_ms % 1000) * 1000;
		int sel = select(0, NULL, &wfds, NULL, &tv);
		if (sel <= 0 || !FD_ISSET(s, &wfds)) {
			closesocket(s);
			return INVALID_SOCKET;
		}
		int so_error = 0;
		int so_len = (int)sizeof(so_error);
		if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&so_error, &so_len) < 0 ||
		    so_error != 0) {
			closesocket(s);
			return INVALID_SOCKET;
		}
	}
	return s;
}

static bool send_all(SOCKET s, const char *data, size_t len, int timeout_ms)
{
	size_t off = 0;
	uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
	while (off < len) {
		int chunk = (len - off) > 65536 ? 65536 : (int)(len - off);
		int n = send(s, data + off, chunk, 0);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n == SOCKET_ERROR) {
			int err = WSAGetLastError();
			if (err != WSAEWOULDBLOCK && err != WSAEINTR)
				return false;
			uint64_t now = now_ms();
			if (now >= deadline)
				return false;
			int remain = (int)(deadline - now);
			if (remain > 50)
				remain = 50;
			fd_set wfds;
			FD_ZERO(&wfds);
			FD_SET(s, &wfds);
			struct timeval tv;
			tv.tv_sec = 0;
			tv.tv_usec = remain * 1000;
			int sel = select(0, NULL, &wfds, NULL, &tv);
			if (sel < 0)
				return false;
			continue;
		}
		return false;
	}
	return true;
}

static DWORD WINAPI sender_thread_proc(LPVOID arg)
{
	(void)arg;
	uint64_t next_connect_ms = 0;

	for (;;) {
		EnterCriticalSection(&ipc_lock);

		if (ipc_sock == INVALID_SOCKET) {
			if (ipc_shutting_down) {
				char *line = ipc_pending_line;
				ipc_pending_line = NULL;
				int port = ipc_port;
				LeaveCriticalSection(&ipc_lock);
				if (line) {
					SOCKET s = connect_to_server(port, SPATIAL_IPC_CONNECT_TIMEOUT_MS);
					if (s != INVALID_SOCKET) {
						send_all(s, line, strlen(line), SPATIAL_IPC_SEND_TIMEOUT_MS);
						closesocket(s);
					}
					free(line);
				}
				break;
			}
			uint64_t now = now_ms();
			if (now < next_connect_ms) {
				DWORD wait = (DWORD)(next_connect_ms - now);
				if (wait > SPATIAL_IPC_RECONNECT_MS)
					wait = SPATIAL_IPC_RECONNECT_MS;
				SleepConditionVariableCS(&ipc_cond, &ipc_lock, wait);
				LeaveCriticalSection(&ipc_lock);
				continue;
			}
			int port = ipc_port;
			LeaveCriticalSection(&ipc_lock);

			SOCKET s = connect_to_server(port, SPATIAL_IPC_CONNECT_TIMEOUT_MS);

			EnterCriticalSection(&ipc_lock);
			if (s != INVALID_SOCKET) {
				ipc_sock = s;
				atomic_fetch_add(&ipc_connect_gen, 1);
				if (!ipc_pending_line && ipc_last_frame) {
					ipc_pending_line = dup_cstr(ipc_last_frame);
				}
			} else if (!ipc_shutting_down) {
				next_connect_ms = now_ms() + SPATIAL_IPC_RECONNECT_MS;
			}
			LeaveCriticalSection(&ipc_lock);
			continue;
		}

		if (ipc_pending_line) {
			char *line = ipc_pending_line;
			ipc_pending_line = NULL;
			SOCKET s = ipc_sock;
			LeaveCriticalSection(&ipc_lock);

			bool ok = send_all(s, line, strlen(line), SPATIAL_IPC_SEND_TIMEOUT_MS);
			free(line);

			EnterCriticalSection(&ipc_lock);
			if (!ok) {
				if (ipc_sock != INVALID_SOCKET) {
					closesocket(ipc_sock);
					ipc_sock = INVALID_SOCKET;
				}
				if (!ipc_shutting_down)
					next_connect_ms = now_ms() + SPATIAL_IPC_RECONNECT_MS;
			}
			LeaveCriticalSection(&ipc_lock);
			continue;
		}

		if (ipc_shutting_down) {
			LeaveCriticalSection(&ipc_lock);
			break;
		}

		SleepConditionVariableCS(&ipc_cond, &ipc_lock, INFINITE);
		LeaveCriticalSection(&ipc_lock);
	}

	EnterCriticalSection(&ipc_lock);
	if (ipc_sock != INVALID_SOCKET) {
		closesocket(ipc_sock);
		ipc_sock = INVALID_SOCKET;
	}
	char *leftover = ipc_pending_line;
	char *last_copy = ipc_last_frame;
	ipc_pending_line = NULL;
	ipc_last_frame = NULL;
	LeaveCriticalSection(&ipc_lock);
	free(leftover);
	free(last_copy);
	return 0;
}

void spatial_ipc_init(void)
{
	if (ipc_started || ipc_shutting_down)
		return;

	if (!ipc_lock_initialized) {
		InitializeCriticalSection(&ipc_lock);
		InitializeConditionVariable(&ipc_cond);
		ipc_lock_initialized = true;
	}
	if (!ipc_atexit_registered) {
		atexit(spatial_ipc_shutdown);
		ipc_atexit_registered = true;
	}

	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return;

	ipc_port = resolve_ipc_port();

	EnterCriticalSection(&ipc_lock);
	if (ipc_started || ipc_shutting_down) {
		LeaveCriticalSection(&ipc_lock);
		WSACleanup();
		return;
	}
	ipc_shutting_down = false;
	ipc_sock = INVALID_SOCKET;
	ipc_pending_line = NULL;
	ipc_last_frame = NULL;
	ipc_thread = CreateThread(NULL, 0, sender_thread_proc, NULL, 0, NULL);
	if (!ipc_thread) {
		LeaveCriticalSection(&ipc_lock);
		WSACleanup();
		return;
	}
	ipc_started = true;
	LeaveCriticalSection(&ipc_lock);
}

static void spatial_ipc_publish_internal(char *line, bool cache_as_last_frame)
{
	if (!line)
		return;
	if (!ipc_lock_initialized) {
		free(line);
		return;
	}

	char *cached = cache_as_last_frame ? dup_cstr(line) : NULL;

	EnterCriticalSection(&ipc_lock);
	if (!ipc_started || ipc_shutting_down) {
		LeaveCriticalSection(&ipc_lock);
		free(line);
		free(cached);
		return;
	}
	char *old = ipc_pending_line;
	ipc_pending_line = line;
	char *old_last = ipc_last_frame;
	ipc_last_frame = cached;
	bool wake = (ipc_sock != INVALID_SOCKET);
	LeaveCriticalSection(&ipc_lock);

	free(old);
	free(old_last);
	if (wake)
		WakeAllConditionVariable(&ipc_cond);
}

void spatial_ipc_publish(char *line)
{
	spatial_ipc_publish_internal(line, true);
}

void spatial_ipc_clear(void)
{
	if (!ipc_lock_initialized)
		return;
	char *line = make_clear_line();
	if (!line) {
		EnterCriticalSection(&ipc_lock);
		char *old_last = ipc_last_frame;
		ipc_last_frame = NULL;
		LeaveCriticalSection(&ipc_lock);
		free(old_last);
		return;
	}
	spatial_ipc_publish_internal(line, false);
}

void spatial_ipc_shutdown(void)
{
	if (!ipc_lock_initialized)
		return;

	EnterCriticalSection(&ipc_lock);
	if (!ipc_started) {
		LeaveCriticalSection(&ipc_lock);
		return;
	}

	char *old_last = ipc_last_frame;
	ipc_last_frame = NULL;
	char *clear_line = make_clear_line();
	if (clear_line) {
		char *old = ipc_pending_line;
		ipc_pending_line = clear_line;
		free(old);
	}
	ipc_shutting_down = true;
	ipc_started = false;
	HANDLE th = ipc_thread;
	ipc_thread = NULL;
	LeaveCriticalSection(&ipc_lock);
	free(old_last);

	WakeAllConditionVariable(&ipc_cond);

	bool joined = false;
	if (th) {
		DWORD w = WaitForSingleObject(th, SPATIAL_IPC_SHUTDOWN_JOIN_MS);
		joined = (w == WAIT_OBJECT_0);
		CloseHandle(th);
	}
	if (joined) {
		EnterCriticalSection(&ipc_lock);
		char *leftover = ipc_pending_line;
		ipc_pending_line = NULL;
		if (ipc_sock != INVALID_SOCKET) {
			closesocket(ipc_sock);
			ipc_sock = INVALID_SOCKET;
		}
		LeaveCriticalSection(&ipc_lock);
		free(leftover);
		WSACleanup();
	}
}

#elif defined(__ANDROID__)

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "xsystem4.h"

#define SPATIAL_IPC_DEFAULT_PORT 18767
#define SPATIAL_IPC_RECONNECT_MS 1500
#define SPATIAL_IPC_CONNECT_TIMEOUT_MS 250
#define SPATIAL_IPC_SEND_TIMEOUT_MS 500

static pthread_mutex_t ipc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ipc_cond;
static bool ipc_cond_initialized;
static bool ipc_cond_monotonic;
static bool ipc_started;
static bool ipc_shutting_down;
static bool ipc_atexit_registered;
static pthread_t ipc_thread;
static int ipc_sock = -1;
static char *ipc_pending_line;
static char *ipc_last_frame;
static int ipc_port = SPATIAL_IPC_DEFAULT_PORT;
static _Atomic uint64_t ipc_seq = 0;

static uint64_t now_monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static struct timespec cond_deadline_after_ms(uint64_t delay_ms)
{
	struct timespec ts;
	clock_gettime(ipc_cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
	ts.tv_sec += (time_t)(delay_ms / 1000ULL);
	long add_ns = (long)((delay_ms % 1000ULL) * 1000000ULL);
	ts.tv_nsec += add_ns;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec += 1;
		ts.tv_nsec -= 1000000000L;
	}
	return ts;
}

static int resolve_ipc_port(void)
{
	int port = SPATIAL_IPC_DEFAULT_PORT;
	if (config.spatial_port > 0 && config.spatial_port <= 65535)
		port = config.spatial_port;

	const char *env = getenv("XSYS4_SPATIAL_PORT");
	if (env && *env) {
		char *end = NULL;
		long v = strtol(env, &end, 10);
		if (end && *end == '\0' && v > 0 && v <= 65535)
			port = (int)v;
	}
	return port;
}

uint64_t spatial_ipc_next_seq(void)
{
	return atomic_fetch_add(&ipc_seq, 1) + 1;
}

int spatial_ipc_pid(void)
{
	return (int)getpid();
}

uint64_t spatial_ipc_hwnd(void)
{
	return 0;
}

static char *make_clear_line(void)
{
	char buf[128];
	unsigned long long seq = (unsigned long long)spatial_ipc_next_seq();
	int n = snprintf(buf, sizeof(buf),
		"{\"v\":1,\"type\":\"clear\",\"pid\":%d,\"seq\":%llu}\n",
		spatial_ipc_pid(), seq);
	if (n <= 0 || (size_t)n >= sizeof(buf))
		return NULL;
	char *line = malloc((size_t)n + 1);
	if (!line)
		return NULL;
	memcpy(line, buf, (size_t)n + 1);
	return line;
}

static int connect_to_server(int port, int timeout_ms)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return -1;

	int nodelay = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

	int flags = fcntl(s, F_GETFL, 0);
	if (flags >= 0)
		fcntl(s, F_SETFL, flags | O_NONBLOCK);

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	int r = connect(s, (struct sockaddr *)&addr, sizeof(addr));
	if (r != 0) {
		if (errno != EINPROGRESS && errno != EWOULDBLOCK) {
			close(s);
			return -1;
		}
		struct pollfd pfd;
		pfd.fd = s;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		int pr = poll(&pfd, 1, timeout_ms);
		if (pr <= 0 || !(pfd.revents & POLLOUT)) {
			close(s);
			return -1;
		}
		int so_error = 0;
		socklen_t so_len = sizeof(so_error);
		if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_error, &so_len) < 0 ||
		    so_error != 0) {
			close(s);
			return -1;
		}
	}
	return s;
}

static bool send_all(int s, const char *data, size_t len, int timeout_ms)
{
	size_t off = 0;
	uint64_t deadline = now_monotonic_ms() + (uint64_t)timeout_ms;
	while (off < len) {
		size_t chunk = (len - off) > 65536 ? 65536 : (len - off);
		ssize_t n = send(s, data + off, chunk, MSG_NOSIGNAL);
		if (n > 0) {
			off += (size_t)n;
			continue;
		}
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				return false;
			uint64_t now = now_monotonic_ms();
			if (now >= deadline)
				return false;
			int remain = (int)(deadline - now);
			if (remain > 50)
				remain = 50;
			struct pollfd pfd;
			pfd.fd = s;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			int pr = poll(&pfd, 1, remain);
			if (pr < 0 && errno != EINTR)
				return false;
			continue;
		}
		return false;
	}
	return true;
}

static void *sender_thread_proc(void *arg)
{
	(void)arg;
	uint64_t next_connect_ms = 0;

	for (;;) {
		pthread_mutex_lock(&ipc_lock);

		if (ipc_sock < 0) {
			if (ipc_shutting_down) {
				char *line = ipc_pending_line;
				ipc_pending_line = NULL;
				int port = ipc_port;
				pthread_mutex_unlock(&ipc_lock);
				if (line) {
					int s = connect_to_server(port, SPATIAL_IPC_CONNECT_TIMEOUT_MS);
					if (s >= 0) {
						send_all(s, line, strlen(line), SPATIAL_IPC_SEND_TIMEOUT_MS);
						close(s);
					}
					free(line);
				}
				break;
			}
			uint64_t now = now_monotonic_ms();
			if (now < next_connect_ms) {
				uint64_t wait_ms = next_connect_ms - now;
				if (wait_ms > SPATIAL_IPC_RECONNECT_MS)
					wait_ms = SPATIAL_IPC_RECONNECT_MS;
				struct timespec ts = cond_deadline_after_ms(wait_ms);
				pthread_cond_timedwait(&ipc_cond, &ipc_lock, &ts);
				pthread_mutex_unlock(&ipc_lock);
				continue;
			}
			int port = ipc_port;
			pthread_mutex_unlock(&ipc_lock);

			int s = connect_to_server(port, SPATIAL_IPC_CONNECT_TIMEOUT_MS);

			pthread_mutex_lock(&ipc_lock);
			if (s >= 0) {
				ipc_sock = s;
				atomic_fetch_add(&ipc_connect_gen, 1);
				if (!ipc_pending_line && ipc_last_frame) {
					ipc_pending_line = dup_cstr(ipc_last_frame);
				}
			} else if (!ipc_shutting_down) {
				next_connect_ms = now_monotonic_ms() + SPATIAL_IPC_RECONNECT_MS;
			}
			pthread_mutex_unlock(&ipc_lock);
			continue;
		}

		if (ipc_pending_line) {
			char *line = ipc_pending_line;
			ipc_pending_line = NULL;
			int s = ipc_sock;
			pthread_mutex_unlock(&ipc_lock);

			bool ok = send_all(s, line, strlen(line), SPATIAL_IPC_SEND_TIMEOUT_MS);
			free(line);

			pthread_mutex_lock(&ipc_lock);
			if (!ok) {
				if (ipc_sock >= 0) {
					close(ipc_sock);
					ipc_sock = -1;
				}
				if (!ipc_shutting_down)
					next_connect_ms = now_monotonic_ms() + SPATIAL_IPC_RECONNECT_MS;
			}
			pthread_mutex_unlock(&ipc_lock);
			continue;
		}

		if (ipc_shutting_down) {
			pthread_mutex_unlock(&ipc_lock);
			break;
		}

		pthread_cond_wait(&ipc_cond, &ipc_lock);
		pthread_mutex_unlock(&ipc_lock);
	}

	pthread_mutex_lock(&ipc_lock);
	if (ipc_sock >= 0) {
		close(ipc_sock);
		ipc_sock = -1;
	}
	char *leftover = ipc_pending_line;
	char *last_copy = ipc_last_frame;
	ipc_pending_line = NULL;
	ipc_last_frame = NULL;
	pthread_mutex_unlock(&ipc_lock);
	free(leftover);
	free(last_copy);
	return NULL;
}

void spatial_ipc_init(void)
{
	pthread_mutex_lock(&ipc_lock);
	if (ipc_started || ipc_shutting_down) {
		pthread_mutex_unlock(&ipc_lock);
		return;
	}
	if (!ipc_cond_initialized) {
		pthread_condattr_t attr;
		if (pthread_condattr_init(&attr) == 0) {
			if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
			    pthread_cond_init(&ipc_cond, &attr) == 0) {
				ipc_cond_monotonic = true;
			} else {
				pthread_cond_init(&ipc_cond, NULL);
				ipc_cond_monotonic = false;
			}
			pthread_condattr_destroy(&attr);
		} else {
			pthread_cond_init(&ipc_cond, NULL);
			ipc_cond_monotonic = false;
		}
		ipc_cond_initialized = true;
	}
	if (!ipc_atexit_registered) {
		atexit(spatial_ipc_shutdown);
		ipc_atexit_registered = true;
	}
	ipc_port = resolve_ipc_port();
	ipc_shutting_down = false;
	ipc_sock = -1;
	ipc_pending_line = NULL;
	ipc_last_frame = NULL;
	if (pthread_create(&ipc_thread, NULL, sender_thread_proc, NULL) == 0) {
		ipc_started = true;
	}
	pthread_mutex_unlock(&ipc_lock);
}

static void spatial_ipc_publish_internal(char *line, bool cache_as_last_frame)
{
	if (!line)
		return;

	char *cached = cache_as_last_frame ? dup_cstr(line) : NULL;

	pthread_mutex_lock(&ipc_lock);
	if (!ipc_started || ipc_shutting_down) {
		pthread_mutex_unlock(&ipc_lock);
		free(line);
		free(cached);
		return;
	}
	char *old = ipc_pending_line;
	ipc_pending_line = line;
	char *old_last = ipc_last_frame;
	ipc_last_frame = cached;
	bool wake = (ipc_sock >= 0);
	pthread_mutex_unlock(&ipc_lock);

	free(old);
	free(old_last);
	if (wake)
		pthread_cond_broadcast(&ipc_cond);
}

void spatial_ipc_publish(char *line)
{
	spatial_ipc_publish_internal(line, true);
}

void spatial_ipc_clear(void)
{
	char *line = make_clear_line();
	if (!line) {
		pthread_mutex_lock(&ipc_lock);
		char *old_last = ipc_last_frame;
		ipc_last_frame = NULL;
		pthread_mutex_unlock(&ipc_lock);
		free(old_last);
		return;
	}
	spatial_ipc_publish_internal(line, false);
}

void spatial_ipc_shutdown(void)
{
	pthread_mutex_lock(&ipc_lock);
	if (!ipc_started) {
		pthread_mutex_unlock(&ipc_lock);
		return;
	}
	char *old_last = ipc_last_frame;
	ipc_last_frame = NULL;
	char *clear_line = make_clear_line();
	if (clear_line) {
		char *old = ipc_pending_line;
		ipc_pending_line = clear_line;
		free(old);
	}
	ipc_shutting_down = true;
	ipc_started = false;
	pthread_t th = ipc_thread;
	pthread_mutex_unlock(&ipc_lock);
	free(old_last);

	pthread_cond_broadcast(&ipc_cond);
	pthread_join(th, NULL);
}

#else /* non-Windows / non-Android / Emscripten stubs */

static uint64_t stub_seq;

void spatial_ipc_init(void) {}
void spatial_ipc_publish(char *line) { free(line); }
void spatial_ipc_clear(void) {}
void spatial_ipc_shutdown(void) {}
uint64_t spatial_ipc_next_seq(void) { return ++stub_seq; }
int spatial_ipc_pid(void) { return 0; }
uint64_t spatial_ipc_hwnd(void) { return 0; }

#endif
