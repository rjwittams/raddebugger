// Copyright (c) 2026 Robert Wittams
// Licensed under the MIT license (https://opensource.org/license/mit/)

#ifndef IPC_STREAM_H
#define IPC_STREAM_H

typedef struct IPC_StreamPeer IPC_StreamPeer;
struct IPC_StreamPeer
{
  SOCK_Endpoint endpoint;
  U64 id;
};
// Preserve this reference when replying. A zero id has no live connection;
// references belong to the session that returned them, not just the address.

typedef struct IPC_Stream IPC_Stream;
struct IPC_Stream
{
  U64 u64[1];
};

internal IPC_Stream ipc_stream_open(U16 listener_port, SOCK_WakeupFunctionType *wakeup_hook);
internal void ipc_stream_close(IPC_Stream session);
// Returns the actual listener address, including an OS-selected port.
internal SOCK_Endpoint ipc_stream_listener_endpoint(IPC_Stream session);

internal B32 ipc_stream_send(IPC_Stream session, SOCK_Protocol protocol, SOCK_Endpoint endpoint, String8 data, U64 endt_us);
// Unlike address-based sends, this never opens a replacement connection.
internal B32 ipc_stream_send_peer(IPC_Stream session, SOCK_Protocol protocol, IPC_StreamPeer peer, String8 data, U64 endt_us);
// Queue an abort, discarding unsent peer output. Control capacity is separate
// from data capacity; success is acceptance, not a synchronous close barrier.
internal B32 ipc_stream_abort_peer(IPC_Stream session, IPC_StreamPeer peer, U64 endt_us);

internal B32 ipc_stream_receive(Arena *arena, IPC_Stream session, SOCK_Protocol *protocol_out, IPC_StreamPeer *peer_out, String8 *data_out, U64 endt_us);

#endif // IPC_STREAM_H
