# IPC and shared sections

[Project overview](../README.md) · [Architecture](Architecture.md) · [Syscall IDL](SYSCALLS_IDL.md)

## Design

IPC has three paths:

- **Events** signal that work is ready or complete.
- **Ports** carry small control messages, such as a service connection, request, or reply.
- **Sections** carry bulk data in shared memory. Audio samples, frame buffers, and command buffers belong in sections, not in port payloads.

Event objects are anonymous. A process creates an event and shares its handle when another process needs to use it. An auto-reset event releases one waiter and then clears; a manual-reset event stays set and releases all waiters until reset. `SetEvent` and `ResetEvent` need `Write` access; `WaitForObject` needs `Read` access.

Named sections are in `\Sections`. An empty name creates an anonymous section in the memory namespace. The section rounds its size up to a page and allocates shared physical frames on first access. Each process maps the same section pages. A read mapping needs `Read`; a write mapping needs both `Read` and `Write` on the handle.

Named server ports are in `\Ports`. A port has one incoming queue for requests from all clients. Each accepted client has a private connection pair: a client end and a server end. The client sends control traffic through its end; the server receives it from the named port and uses the server end to send to that client.

Ports and connection handles have no access checks. UnDOS has no users, tokens, ACLs, or security descriptors. A process that can open a port name can request a connection. The server decides whether to accept the request from its payload.

## Connection setup and state

`ConnectPort` queues a `ConnectionRequest` and waits for the server. The server reads it with `ReceivePortMessage`, then calls `AcceptPortConnection` or `RejectPortConnection` with its `requestId`. An accepted connection gives each side its own connection handle. A rejected connection returns the server's status and payload in the connect response.

```mermaid
stateDiagram-v2
    [*] --> Pending: ConnectPort
    Pending --> Connected: AcceptPortConnection
    Pending --> Rejected: RejectPortConnection / port close
    Pending --> Abandoned: client timeout / exit
    Connected --> Closed: either end closes / port close
    Rejected --> [*]
    Abandoned --> [*]
    Closed --> [*]
```

Only `Pending` connections can be accepted or rejected. A request can be completed once. If a client abandons a request, a later accept or reject returns `NOT_FOUND`. Closing a server port rejects pending clients and closes accepted connections.

## Messages and limits

The wire header is `PortMessageHeaderV1`. It carries the message type, `messageId`, `requestId`, status, connection handle, payload size, and up to four transferred handles with their access masks. The payload is copied into kernel-owned memory before the message enters a queue.

| Limit | Value |
|---|---:|
| Payload | 256 bytes |
| Transferred handles per message | 4 |
| Queue depth per port or connection | 32 messages |
| Pending connection requests per port | 32 |
| Open requests per connection | 32 |

A port message is one of these types:

- `ConnectionRequest`: carries a `requestId`; it has no server-side connection handle yet.
- `Request`: carries a `messageId` that the server can pass to `ReplyPort`.
- `Datagram`: one-way message; it is not replyable.
- `Reply`: response to a `CallPort` request or connection setup.
- `ConnectionClosed`: tells the peer that a connection end closed.

`SendPortMessage` sends a datagram and returns `RETRY` when the destination queue is full. Send, call, and reply operations on a non-connected connection fail with a disconnect status. Receive waits on the port or client-connection queue. The port and connection are waitable while their queue has messages. Timeout `0` polls; `WaitTimeout_Infinite` waits without a deadline. User-mode waits are alertable, so process exit ends them.

## Calls, replies, and datagrams

`CallPort` sends a `Request` and waits for its matching reply, timeout, or disconnect. A reply is routed to the waiting call. It does not enter the general client receive queue. A client datagram therefore cannot delay or satisfy a call.

The server records a `messageId` only when it receives a `Request`. `ReplyPort` accepts only an open request id. A datagram id, unknown id, or completed call returns `NOT_FOUND`. If a call times out or is interrupted, the caller unlinks its wait record before returning; a late reply cannot write to the old call's stack frame.

## Handle transfer

A message can transfer at most four handles. For each handle, the sender must have `Duplicate` access. The requested access must be a subset of the sender's access. The receiver gets new handle values with the requested, possibly narrowed, access. The receiver can also request an expected object type through the kernel receive API.

The kernel reserves all destination handle slots before it binds any handle. If a receive cannot reserve every slot, it binds none, returns `ResourceLimitExceeded`, and keeps the message at the head of the queue. This preserves order but causes **head-of-line blocking**: later messages in that queue wait until the receiver frees enough handles. Messages that are never received release their object references when the queue drains.

`DuplicateHandle` uses the same rules: the source handle must grant `Duplicate`, and the new access mask must be a subset of the source mask.

## Object lifetime and rundown

A `KObject` reference count tracks kernel ownership. Its `handle_count` tracks process handles and is separate from the reference count. Kernel references, including directory entries, queued messages, and peer metadata, do not count as process handles.

When the last process handle closes, `ProcessHandleTable` calls `OnLastHandleClosed()` outside its mutex. A port removes its name from `\Ports`, rejects pending connections, closes connected pairs, and drains its queue. A connection fails pending calls, signals the peer with `ConnectionClosed`, clears peer links, and drains its queue. The queue is drained under the wait lock, but message objects are destroyed after the lock is released. This breaks temporary references from queued messages back to a port or connection.

After a client closes, the server end remains in the port's connection list
until the server closes it. Server-end rundown removes it from the list even
when the client already closed the connection.

The object reference count keeps memory valid while kernel work still uses an object. The handle count determines when user-owned IPC work must run down.

## Syscalls

IPC syscalls use the `700`–`799` range in `undos-abi/IDL/ipcsyscall.txt`:

| Range | Operations |
|---|---|
| `700`–`703` | Create, set, reset, and wait for events |
| `710`–`713` | Create/open, map, and unmap shared sections |
| `720`–`727` | Create/connect/send/receive/call/reply and accept/reject port connections |
| `730` | Duplicate a handle |

The old `PROC` event entries `[203]`, `[205]`, `[206]`, and `[216]` were removed. `PROC WaitProcess` remains. This is an ABI change; rebuild the SDK, loader, applications, and disk image together.

`ConnectPort`, `CallPort`, and `ReceivePortMessage` require a 256-byte output payload buffer, matching the fixed maximum. Port payloads are control data only; use a section for larger data.

## Consumers

- **CRT IPC wrappers:** `<undoscrt/ipc.h>` provides C wrappers (`UndosCreateEvent`, `UndosCreateSection`, `UndosMapSection`, `UndosCreatePort`, `UndosConnectPort`, `UndosCallPort`, and related functions) over the `700`–`730` syscalls. See [SDK](SDK.md).
- **Audio engine (`AUDIOEN.ELF`):** serves `\Ports\Audio` for shared-mode audio sessions using control messages over ports, PCM ring buffers in anonymous sections, and per-session space events. Clients use `UnDOS::Audio` (`<undosaudio/audio.h>`). See [Audio](Audio.md).
- **Planned consumers:** a user-mode window manager (`\Ports\WindowManager`, design only) is described in [Window Manager Split](WindowManagerSplit.md).

## Related code

- Kernel API: `kernel/API/include/kernel/ipc.hpp` and `kernel/API/include/kernel/kobject/KPort.hpp`.
- Executive implementation: `kernel/Components/Executive/src/ipc/`.
- Syscall declarations: `undos-abi/IDL/ipcsyscall.txt`.
- Hosted tests: `Tests/Hosted/tests/ipc_*_test.cpp`.
