// Copyright (c) 2026 Robert Wittams
// Licensed under the MIT license (https://opensource.org/license/mit/)

#include <sys/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>

typedef int IPC_OS_Socket;
typedef socklen_t IPC_OS_SocketLen;
typedef struct pollfd IPC_OS_PollFD;
typedef pthread_mutex_t IPC_OS_Mutex;
typedef pthread_cond_t IPC_OS_CondVar;
#define IPC_OS_SocketInvalid -1

#if OS_MAC
# define IPC_OS_SEND_FLAGS 0
#else
# define IPC_OS_SEND_FLAGS MSG_NOSIGNAL
#endif

internal IPC_OS_Socket ipc_os_socket(void){ return socket(AF_INET, SOCK_STREAM, 0); }
internal void ipc_os_close(IPC_OS_Socket fd){ close(fd); }
internal B32 ipc_os_pending(void){ return errno == EINPROGRESS; }
internal B32 ipc_os_would_block(void){ return errno == EAGAIN || errno == EWOULDBLOCK; }
internal S64 ipc_os_send(IPC_OS_Socket fd, void *data, U64 size){ return POSIX_RETRY_ON_EINTR(send(fd, data, size, IPC_OS_SEND_FLAGS)); }
internal S64 ipc_os_recv(IPC_OS_Socket fd, void *data, U64 size){ return POSIX_RETRY_ON_EINTR(recv(fd, data, size, 0)); }
internal IPC_OS_Socket ipc_os_accept(IPC_OS_Socket fd, struct sockaddr *addr, IPC_OS_SocketLen *size){ return POSIX_RETRY_ON_EINTR(accept(fd, addr, size)); }
internal int ipc_os_poll(IPC_OS_PollFD *fds, U64 count){ return POSIX_RETRY_ON_EINTR(poll(fds, (nfds_t)count, -1)); }
internal B32 ipc_os_pair(IPC_OS_Socket pair[2]){ return socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0; }
internal B32 ipc_os_mutex_init(IPC_OS_Mutex *mutex){ return pthread_mutex_init(mutex, 0) == 0; }
internal void ipc_os_mutex_destroy(IPC_OS_Mutex *mutex){ pthread_mutex_destroy(mutex); }
internal void ipc_os_mutex_take(IPC_OS_Mutex *mutex){ pthread_mutex_lock(mutex); }
internal void ipc_os_mutex_drop(IPC_OS_Mutex *mutex){ pthread_mutex_unlock(mutex); }
internal void ipc_os_cond_destroy(IPC_OS_CondVar *cv){ pthread_cond_destroy(cv); }
internal void ipc_os_cond_broadcast(IPC_OS_CondVar *cv){ pthread_cond_broadcast(cv); }

internal B32
ipc_os_prepare(IPC_OS_Socket fd)
{
  int flags = fcntl(fd, F_GETFL);
  B32 result = flags != -1 && fcntl(fd, F_SETFL, flags|O_NONBLOCK) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
#if OS_MAC
  int no_sigpipe = 1;
  result = result && setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) == 0;
#endif
  return result;
}

internal B32
ipc_os_listener_options(IPC_OS_Socket fd)
{
  int reuse = 1;
  return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0;
}

internal B32
ipc_os_cond_init(IPC_OS_CondVar *cv)
{
#if OS_MAC
  return pthread_cond_init(cv, 0) == 0;
#else
  pthread_condattr_t attr;
  if(pthread_condattr_init(&attr) != 0) { return 0; }
  B32 result = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 && pthread_cond_init(cv, &attr) == 0;
  pthread_condattr_destroy(&attr);
  return result;
#endif
}

internal B32
ipc_os_wait(IPC_OS_CondVar *cv, IPC_OS_Mutex *mutex, U64 endt_us)
{
  if(endt_us == max_U64) { return pthread_cond_wait(cv, mutex) == 0; }
  U64 now_us = now_time_us();
  if(endt_us <= now_us) { return 0; }
#if OS_MAC
  U64 left_us = endt_us-now_us;
  struct timespec timeout = {(time_t)(left_us/Million(1)), (long)((left_us%Million(1))*Thousand(1))};
  return pthread_cond_timedwait_relative_np(cv, mutex, &timeout) == 0;
#else
  struct timespec timeout = {(time_t)(endt_us/Million(1)), (long)((endt_us%Million(1))*Thousand(1))};
  return pthread_cond_timedwait(cv, mutex, &timeout) == 0;
#endif
}
