// Copyright (c) 2026 Robert Wittams
// Licensed under the MIT license (https://opensource.org/license/mit/)

#if OS_WINDOWS
# include "ipc_stream_win32.c"
#else
# include "ipc_stream_posix.c"
#endif

#define IPC_IO_CONNECTION_LIMIT 64

typedef struct IPC_IO_Packet IPC_IO_Packet;
struct IPC_IO_Packet
{
  IPC_IO_Packet *next;
  IPC_StreamPeer peer;
  String8 data;
  U64 pos;
};

typedef struct IPC_IO_Connection IPC_IO_Connection;
struct IPC_IO_Connection
{
  IPC_IO_Connection *next;
  IPC_StreamPeer peer;
  IPC_OS_Socket fd;
  B32 connecting;
  B32 outgoing;
  B32 ended;
  B32 read_hangup;
  IPC_IO_Packet *first_send;
  IPC_IO_Packet *last_send;
};

typedef struct IPC_IO_Session IPC_IO_Session;
struct IPC_IO_Session
{
  IPC_OS_Socket listener;
  IPC_OS_Socket wakeup[2];
  Thread io_thread;
  SOCK_WakeupFunctionType *wakeup_hook;
  IPC_OS_Mutex mutex;
  IPC_OS_CondVar cv;
  B32 stopping;
  U64 send_bytes;
  U64 recv_bytes;
  IPC_StreamPeer aborts[IPC_IO_CONNECTION_LIMIT];
  U64 abort_count;
  IPC_IO_Packet *first_send;
  IPC_IO_Packet *last_send;
  IPC_IO_Packet *first_recv;
  IPC_IO_Packet *last_recv;
};

// Queue memory is bounded; oversized sends fail rather than truncate.
read_only global U64 ipc_io_queue_limit = MB(16);
global U64 ipc_io_last_peer_id;

////////////////////////////////
//~ Socket Session Queues

internal void
ipc_io_wake(IPC_IO_Session *s)
{
  U8 byte = 0;
  ipc_os_send(s->wakeup[1], &byte, sizeof(byte));
}

internal U64
ipc_io_peer_id_alloc(void)
{
  U64 current = ins_atomic_u64_eval(&ipc_io_last_peer_id);
  while(current != max_U64)
  {
    U64 observed = ins_atomic_u64_eval_cond_assign(&ipc_io_last_peer_id, current+1, current);
    if(observed == current) { return current+1; }
    current = observed;
  }
  return 0;
}

internal IPC_IO_Packet *
ipc_io_packet_alloc(IPC_StreamPeer peer, String8 data)
{
  IPC_IO_Packet *p = malloc(sizeof(*p)+data.size);
  if(p != 0)
  {
    *p = (IPC_IO_Packet){0};
    p->peer = peer;
    p->data = str8((U8 *)(p+1), data.size);
    if(data.size != 0) { MemoryCopy(p->data.str, data.str, data.size); }
  }
  return p;
}

internal void
ipc_io_send_release(IPC_IO_Session *s, IPC_IO_Packet *p)
{
  ipc_os_mutex_take(&s->mutex);
  s->send_bytes -= sizeof(*p)+p->data.size;
  ipc_os_cond_broadcast(&s->cv);
  ipc_os_mutex_drop(&s->mutex);
  free(p);
}

internal U64
ipc_io_recv_space(IPC_IO_Session *s)
{
  ipc_os_mutex_take(&s->mutex);
  U64 result = ipc_io_queue_limit-s->recv_bytes;
  ipc_os_mutex_drop(&s->mutex);
  return result;
}

internal B32
ipc_io_receive(IPC_IO_Session *s, IPC_StreamPeer peer, String8 data)
{
  IPC_IO_Packet *p = ipc_io_packet_alloc(peer, data);
  ipc_os_mutex_take(&s->mutex);
  B32 result = p != 0 && sizeof(*p)+data.size <= ipc_io_queue_limit-s->recv_bytes;
  if(result)
  {
    SLLQueuePush(s->first_recv, s->last_recv, p);
    s->recv_bytes += sizeof(*p)+data.size;
  }
  else
  {
    if(p == 0 || data.size != 0) { s->stopping = 1; }
    free(p);
  }
  ipc_os_cond_broadcast(&s->cv);
  ipc_os_mutex_drop(&s->mutex);
  if(result && s->wakeup_hook != 0) { s->wakeup_hook(); }
  return result;
}

// Connections belong only to the I/O thread; callers exchange owned packets.
internal void
ipc_io_connection_end(IPC_IO_Session *s, IPC_IO_Connection *c)
{
  if(c->ended) { return; }
  c->ended = 1;
  ipc_os_close(c->fd);
  c->fd = IPC_OS_SocketInvalid;
  for(IPC_IO_Packet *p = c->first_send, *next = 0; p != 0; p = next)
  {
    next = p->next;
    ipc_io_send_release(s, p);
  }
  c->first_send = c->last_send = 0;
}

internal void
ipc_io_connection_close(IPC_IO_Session *s, IPC_IO_Connection **first, IPC_IO_Connection *c)
{
  IPC_IO_Connection **link = first;
  while(*link != c) { link = &(*link)->next; }
  *link = c->next;
  ipc_io_connection_end(s, c);
  free(c);
}

// Keep ended connections in their bounded slots until EOF has queue space.
internal B32
ipc_io_publish_ends(IPC_IO_Session *s, IPC_IO_Connection **first, U64 *count)
{
  for(IPC_IO_Connection *c = *first, *next = 0; c != 0; c = next)
  {
    next = c->next;
    if(!c->ended) { continue; }
    if(ipc_io_recv_space(s) < sizeof(IPC_IO_Packet)) { break; }
    if(!ipc_io_receive(s, c->peer, str8_zero())) { return 0; }
    ipc_io_connection_close(s, first, c);
    *count -= 1;
  }
  return 1;
}

////////////////////////////////
//~ Session I/O Thread

internal void
ipc_io_thread(void *ptr)
{
  IPC_IO_Session *s = (IPC_IO_Session *)ptr;
  IPC_IO_Connection *first = 0;
  U64 connection_count = 0;
  ThreadNameF("socket_io");
  for(;;)
  {
    Temp scratch = scratch_begin(0, 0);
    ipc_os_mutex_take(&s->mutex);
    B32 stopping = s->stopping;
    IPC_IO_Packet *sends = s->first_send;
    s->first_send = s->last_send = 0;
    U64 abort_count = s->abort_count;
    IPC_StreamPeer aborts[IPC_IO_CONNECTION_LIMIT];
    MemoryCopy(aborts, s->aborts, abort_count*sizeof(*aborts));
    s->abort_count = 0;
    ipc_os_cond_broadcast(&s->cv);
    ipc_os_mutex_drop(&s->mutex);

    for(U64 idx = 0; idx < abort_count; idx += 1)
    {
      IPC_IO_Connection *c = first;
      while(c != 0 && !MemoryMatchStruct(&c->peer, &aborts[idx])) { c = c->next; }
      if(c != 0)
      {
        ipc_io_connection_end(s, c);
      }
    }

    for(IPC_IO_Packet *p = sends, *next = 0; p != 0; p = next)
    {
      next = p->next;
      p->next = 0;
      IPC_IO_Connection *c = first;
      while(c != 0)
      {
        if(!c->ended && MemoryMatchStruct(&c->peer.endpoint, &p->peer.endpoint) &&
           (p->peer.id != 0 ? c->peer.id == p->peer.id : c->outgoing)) { break; }
        c = c->next;
      }
      if(!stopping && c == 0 && p->peer.id == 0 && connection_count < IPC_IO_CONNECTION_LIMIT)
      {
        IPC_OS_Socket fd = ipc_os_socket();
        if(fd != IPC_OS_SocketInvalid)
        {
          struct sockaddr_in addr = {0};
          addr.sin_family = AF_INET;
          addr.sin_port = htons(p->peer.endpoint.port);
          MemoryCopy(&addr.sin_addr, p->peer.endpoint.address_u8, sizeof(addr.sin_addr));
          if(ipc_os_prepare(fd))
          {
            int code = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
            if(code == 0 || ipc_os_pending())
            {
              c = calloc(1, sizeof(*c));
              if(c != 0)
              {
                c->peer.id = ipc_io_peer_id_alloc();
                if(c->peer.id == 0) { free(c); c = 0; }
              }
              if(c != 0)
              {
                c->fd = fd;
                c->peer.endpoint = p->peer.endpoint;
                c->connecting = code != 0;
                c->outgoing = 1;
                SLLStackPush(first, c);
                connection_count += 1;
              }
            }
          }
          if(c == 0) { ipc_os_close(fd); }
        }
      }
      if(!stopping && c != 0) { SLLQueuePush(c->first_send, c->last_send, p); }
      else
      {
        if(!stopping && p->peer.id == 0) { ipc_io_receive(s, p->peer, str8_zero()); }
        ipc_io_send_release(s, p);
      }
    }
    if(stopping) { scratch_end(scratch); break; }
    if(!ipc_io_publish_ends(s, &first, &connection_count)) { scratch_end(scratch); break; }

    IPC_OS_PollFD *fds = push_array(scratch.arena, IPC_OS_PollFD, connection_count+2);
    IPC_IO_Connection **connections = push_array(scratch.arena, IPC_IO_Connection *, connection_count+2);
    U64 count = 1;
    U64 space = ipc_io_recv_space(s);
    fds[0] = (IPC_OS_PollFD){s->wakeup[0], POLLIN, 0};
    if(connection_count < IPC_IO_CONNECTION_LIMIT && space > sizeof(IPC_IO_Packet))
    {
      fds[count++] = (IPC_OS_PollFD){s->listener, POLLIN, 0};
    }
    for(IPC_IO_Connection *c = first; c != 0; c = c->next)
    {
      if(c->ended) { continue; }
      short events = 0;
      if(!c->connecting && space > sizeof(IPC_IO_Packet)) { events |= POLLIN; }
      if(c->connecting || c->first_send != 0) { events |= POLLOUT; }
      if(c->read_hangup && space <= sizeof(IPC_IO_Packet)) { events = 0; }
      // Omit backpressured readers, including their unmaskable HUP events.
      if(events != 0)
      {
        fds[count] = (IPC_OS_PollFD){c->fd, events, 0};
        connections[count] = c;
        count += 1;
      }
    }
    int ready = ipc_os_poll(fds, count);
    if(ready < 0)
    {
      ipc_os_mutex_take(&s->mutex);
      s->stopping = 1;
      ipc_os_cond_broadcast(&s->cv);
      ipc_os_mutex_drop(&s->mutex);
      scratch_end(scratch);
      break;
    }
    if(fds[0].revents != 0)
    {
      U8 bytes[128];
      while(ipc_os_recv(s->wakeup[0], bytes, sizeof(bytes)) > 0) {}
    }
    for(U64 idx = 1; idx < count; idx += 1)
    {
      IPC_IO_Connection *c = connections[idx];
      short events = fds[idx].revents;
      if(events == 0) { continue; }
      if(c == 0)
      {
        if(events & POLLIN)
        {
          struct sockaddr_in addr = {0};
          IPC_OS_SocketLen size = sizeof(addr);
          IPC_OS_Socket fd = ipc_os_accept(s->listener, (struct sockaddr *)&addr, &size);
          if(fd != IPC_OS_SocketInvalid)
          {
            IPC_IO_Connection *accepted = 0;
            if(ipc_os_prepare(fd)) { accepted = calloc(1, sizeof(*accepted)); }
            if(accepted != 0)
            {
              accepted->peer.id = ipc_io_peer_id_alloc();
              if(accepted->peer.id == 0) { free(accepted); accepted = 0; }
            }
            if(accepted != 0)
            {
              accepted->fd = fd;
              accepted->peer.endpoint.port = ntohs(addr.sin_port);
              MemoryCopy(accepted->peer.endpoint.address_u8, &addr.sin_addr, sizeof(addr.sin_addr));
              SLLStackPush(first, accepted);
              connection_count += 1;
            }
            else { ipc_os_close(fd); }
          }
        }
        continue;
      }
      if(events & (POLLHUP|POLLERR)) { c->read_hangup = 1; }
      B32 disconnected = (events & POLLNVAL) != 0;
      if(c->connecting && events & (POLLOUT|POLLERR|POLLHUP))
      {
        int error = 0;
        IPC_OS_SocketLen size = sizeof(error);
        disconnected = getsockopt(c->fd, SOL_SOCKET, SO_ERROR, (char *)&error, &size) != 0 || error != 0;
        c->connecting = 0;
      }
      // Drain data before acting on HUP; recv(0) ends this endpoint once.
      space = ipc_io_recv_space(s);
      if(!disconnected && !c->connecting && events & (POLLIN|POLLHUP|POLLERR) && space > sizeof(IPC_IO_Packet))
      {
        U8 bytes[4096];
        U64 cap = Min(sizeof(bytes), space-sizeof(IPC_IO_Packet));
        S64 n = ipc_os_recv(c->fd, bytes, cap);
        if(n > 0) { ipc_io_receive(s, c->peer, str8(bytes, (U64)n)); }
        else if(n == 0 || !ipc_os_would_block()) { disconnected = 1; }
      }
      if(!disconnected && !c->connecting && events & POLLOUT && c->first_send != 0)
      {
        IPC_IO_Packet *p = c->first_send;
        S64 n = ipc_os_send(c->fd, p->data.str+p->pos, p->data.size-p->pos);
        if(n > 0)
        {
          p->pos += (U64)n;
          if(p->pos == p->data.size)
          {
            SLLQueuePop(c->first_send, c->last_send);
            ipc_io_send_release(s, p);
          }
        }
        else if(n == 0 || !ipc_os_would_block()) { disconnected = 1; }
      }
      if(disconnected)
      {
        ipc_io_connection_end(s, c);
      }
    }
    B32 published = ipc_io_publish_ends(s, &first, &connection_count);
    scratch_end(scratch);
    if(!published) { break; }
  }
  while(first != 0) { ipc_io_connection_close(s, &first, first); }
}

////////////////////////////////
//~ Session Interface

internal IPC_Stream
ipc_stream_open(U16 listener_port, SOCK_WakeupFunctionType *wakeup_hook)
{
  IPC_Stream result = {0};
  IPC_OS_Socket fd = ipc_os_socket();
  if(fd != IPC_OS_SocketInvalid)
  {
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(listener_port);
    if(ipc_os_prepare(fd) && ipc_os_listener_options(fd) &&
       bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(fd, SOMAXCONN) == 0)
    {
      IPC_IO_Session *s = calloc(1, sizeof(*s));
      if(s != 0)
      {
        s->listener = fd;
        s->wakeup_hook = wakeup_hook;
        s->wakeup[0] = s->wakeup[1] = IPC_OS_SocketInvalid;
        if(ipc_os_pair(s->wakeup) &&
           ipc_os_prepare(s->wakeup[0]) && ipc_os_prepare(s->wakeup[1]))
        {
          if(ipc_os_mutex_init(&s->mutex))
          {
            if(ipc_os_cond_init(&s->cv))
            {
              s->io_thread = thread_launch(ipc_io_thread, s);
              if(s->io_thread.u64[0] != 0) { result.u64[0] = (U64)s; }
              else { ipc_os_cond_destroy(&s->cv); }
            }
            if(result.u64[0] == 0) { ipc_os_mutex_destroy(&s->mutex); }
          }
        }
        if(result.u64[0] == 0)
        {
          if(s->wakeup[0] != IPC_OS_SocketInvalid) { ipc_os_close(s->wakeup[0]); }
          if(s->wakeup[1] != IPC_OS_SocketInvalid) { ipc_os_close(s->wakeup[1]); }
          free(s);
        }
      }
    }
    if(result.u64[0] == 0) { ipc_os_close(fd); }
  }
  return result;
}

internal void
ipc_stream_close(IPC_Stream session)
{
  IPC_IO_Session *s = (IPC_IO_Session *)session.u64[0];
  if(s != 0)
  {
    ipc_os_mutex_take(&s->mutex);
    s->stopping = 1;
    ipc_os_cond_broadcast(&s->cv);
    ipc_os_mutex_drop(&s->mutex);
    ipc_io_wake(s);
    thread_join(s->io_thread, max_U64);
    ipc_os_close(s->listener);
    ipc_os_close(s->wakeup[0]);
    ipc_os_close(s->wakeup[1]);
    for(IPC_IO_Packet *p = s->first_send, *next = 0; p != 0; p = next) { next = p->next; free(p); }
    for(IPC_IO_Packet *p = s->first_recv, *next = 0; p != 0; p = next) { next = p->next; free(p); }
    ipc_os_cond_destroy(&s->cv);
    ipc_os_mutex_destroy(&s->mutex);
    free(s);
  }
}

internal SOCK_Endpoint
ipc_stream_listener_endpoint(IPC_Stream session)
{
  SOCK_Endpoint result = {0};
  IPC_IO_Session *s = (IPC_IO_Session *)session.u64[0];
  if(s != 0)
  {
    struct sockaddr_in addr = {0};
    IPC_OS_SocketLen size = sizeof(addr);
    if(getsockname(s->listener, (struct sockaddr *)&addr, &size) == 0)
    {
      result.port = ntohs(addr.sin_port);
      MemoryCopy(result.address_u8, &addr.sin_addr, sizeof(addr.sin_addr));
    }
  }
  return result;
}

// Success means the whole buffer was queued, not acknowledged by the peer.
internal B32
ipc_io_send(IPC_Stream session, SOCK_Protocol protocol, IPC_StreamPeer peer, String8 data, U64 endt_us)
{
  IPC_IO_Session *s = (IPC_IO_Session *)session.u64[0];
  SOCK_Endpoint endpoint = peer.endpoint;
  if(s == 0 || protocol != SOCK_Protocol_TCP || endpoint.kind != SOCK_EndpointKind_IPv4 || endpoint.port == 0 ||
     data.size > ipc_io_queue_limit-sizeof(IPC_IO_Packet)) { return 0; }
  if(data.size == 0) { return 1; }
  U64 size = sizeof(IPC_IO_Packet)+data.size;
  B32 result = 0;
  ipc_os_mutex_take(&s->mutex);
  while(!s->stopping && size > ipc_io_queue_limit-s->send_bytes)
  {
    if(!ipc_os_wait(&s->cv, &s->mutex, endt_us)) { break; }
  }
  if(!s->stopping && size <= ipc_io_queue_limit-s->send_bytes)
  {
    IPC_IO_Packet *p = ipc_io_packet_alloc(peer, data);
    if(p != 0)
    {
      SLLQueuePush(s->first_send, s->last_send, p);
      s->send_bytes += size;
      result = 1;
    }
  }
  ipc_os_mutex_drop(&s->mutex);
  if(result) { ipc_io_wake(s); }
  return result;
}

internal B32
ipc_stream_send(IPC_Stream session, SOCK_Protocol protocol, SOCK_Endpoint endpoint, String8 data, U64 endt_us)
{
  return ipc_io_send(session, protocol, (IPC_StreamPeer){.endpoint = endpoint}, data, endt_us);
}

internal B32
ipc_stream_send_peer(IPC_Stream session, SOCK_Protocol protocol, IPC_StreamPeer peer, String8 data, U64 endt_us)
{
  if(peer.id == 0) { return 0; }
  return ipc_io_send(session, protocol, peer, data, endt_us);
}

internal B32
ipc_stream_abort_peer(IPC_Stream session, IPC_StreamPeer peer, U64 endt_us)
{
  IPC_IO_Session *s = (IPC_IO_Session *)session.u64[0];
  if(s == 0 || peer.id == 0) { return 0; }
  B32 result = 0;
  ipc_os_mutex_take(&s->mutex);
  for(;;)
  {
    if(s->stopping) { break; }
    for(U64 idx = 0; idx < s->abort_count; idx += 1)
    {
      if(MemoryMatchStruct(&s->aborts[idx], &peer)) { result = 1; break; }
    }
    if(result) { break; }
    if(s->abort_count < ArrayCount(s->aborts))
    {
      s->aborts[s->abort_count++] = peer;
      result = 1;
      break;
    }
    if(!ipc_os_wait(&s->cv, &s->mutex, endt_us)) { break; }
  }
  ipc_os_mutex_drop(&s->mutex);
  if(result) { ipc_io_wake(s); }
  return result;
}

// Each result is a stream chunk. A zero-length result is peer EOF.
internal B32
ipc_stream_receive(Arena *arena, IPC_Stream session, SOCK_Protocol *protocol_out, IPC_StreamPeer *peer_out, String8 *data_out, U64 endt_us)
{
  IPC_IO_Session *s = (IPC_IO_Session *)session.u64[0];
  if(s == 0) { return 0; }
  ipc_os_mutex_take(&s->mutex);
  while(!s->stopping && s->first_recv == 0)
  {
    if(!ipc_os_wait(&s->cv, &s->mutex, endt_us)) { break; }
  }
  IPC_IO_Packet *p = s->first_recv;
  if(p != 0)
  {
    SLLQueuePop(s->first_recv, s->last_recv);
    s->recv_bytes -= sizeof(*p)+p->data.size;
  }
  ipc_os_mutex_drop(&s->mutex);
  if(p == 0) { return 0; }
  *protocol_out = SOCK_Protocol_TCP;
  *peer_out = p->peer;
  *data_out = str8_copy(arena, p->data);
  free(p);
  ipc_io_wake(s);
  return 1;
}
