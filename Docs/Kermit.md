# Kermit receive

[Project overview](../README.md)

`KRECV.ELF` receives files through its inherited standard input and sends
Kermit replies through standard output. Use it from the serial shell to
transfer files on the same connection. It does not open a serial device or
select hardware resources.

The default boot does not start a serial shell. Init starts `serlog` on
`/Device/Serial0` instead of Agetty, so KRECV over serial does not work in the
default boot. A serial shell needs `/System/agetty.elf` to be started on the
port; init has no option for this.

## Receive files

Build the applications or image with `Tools/build.py` as described in
[Development](Development.md). Image assembly installs `/System/krecv.elf`.

At the UnDOS serial-shell prompt, run:

```text
run /System/krecv.elf /System
```

The optional argument is an existing absolute destination directory. The
default is `/`. Wait for the ready message, then start Kermit SEND on the
connected host. With C-Kermit, return from CONNECT to its command prompt
with Ctrl-backslash followed by C, then use:

```text
set file type binary
send /host/path/file.bin FILE.BIN
connect
```

`FILE.BIN` is the remote filename. Use a plain FAT 8.3 name, without a path.
Existing files are never replaced. A name with directory separators, spaces,
or an unsupported length fails the transfer instead of being shortened.
The host must use the serial settings already used for the shell. Disable
software and hardware flow control in the host terminal (`set flow none` in
C-Kermit); KRECV uses raw, eight-bit TTY input during the transfer and restores
the saved configuration on exit.

The sender can send a batch. Files are stored as bytes, without newline or
character-set conversion. Select binary mode on the sender for exact file
contents, including ELF images. After the final ACK, KRECV stays active for
ten seconds to answer a repeated end-of-transmission packet if that ACK was
lost. The shell prompt then returns.

Cancel with the sender's cancellation command, or send three consecutive
Ctrl-C bytes through the connection. Incomplete files are deleted through their
open handle and then closed.
Completed files in a batch remain. A failed cleanup is reported explicitly;
remove the incomplete file before retrying.

## Protocol and storage limits

KRECV uses the [E-Kermit 1.8](https://kermitproject.org/archivefiles/ek18.html)
protocol core with an UnDOS I/O and packet-validation adapter. The core is
built in receive-only, stop-and-wait mode: short packets with a maximum
length field of 94, modulo-64 sequence numbers, type-1 checksums, control
quoting, negotiated eighth-bit quoting and repeat compression, duplicate ACK replay, NAK/retry
handling, EOF discard, and batch termination. It does not advertise long
packets, sliding windows, CRC checks, attributes, server commands,
or resume. A sender must honor this negotiation. Input must be a blocking
TTY reader with configuration support, as supplied by the shell; arbitrary
file input and pipes are not supported.

The native FAT12/16/32 driver supports exclusive creation and sequential
writes to the newly created file. KRECV syncs and closes each file before
acknowledging EOF. It does not implement replacement, append, or updates to an
existing file. See [Storage](Storage.md#receive-file-output). A write or sync
failure aborts the transfer. Device failures and power loss can leave partial
filesystem changes; crash consistency is not guaranteed.

The hosted protocol check is:

```sh
python3 Tests/Hosted/tests/check-krecv.py
```

It uses the production receiver and also checks a real C-Kermit sender over
a pseudo-terminal when C-Kermit is installed. Hosted `[fat-stream]` tests
check FAT12/16/32 content after an unmount/remount, exclusive creation, and
full-volume cleanup. Transfer on physical serial hardware is **unverified**.

E-Kermit is distributed under the revised BSD 3-clause license. Its copyright,
conditions and disclaimer are in [COPYING](../userspace-apps/Krecv/ek18/COPYING), and
are included with the binary as `EK18.TXT`. The local core changes fix
empty-file completion, write-failure propagation, checksum negotiation,
and bounded ACK and error packets.

Protocol reference: [Kermit packet reference](https://www.kermitproject.org/kpackets.html).
