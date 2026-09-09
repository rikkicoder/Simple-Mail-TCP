
# SimpleMail: SMTP2 + SMP

> A command-line mail system implemented in C using TCP socket programming.

**Course:** CS39006 Computer Network Lab, Mini Project 2
**Student:** Thota Rithvik
**Roll No.:** 23CS10072

## Overview

SimpleMail is a client-server email system based on the requirements in `CS39006_Mini_Project_2.pdf`. It provides two custom, text-based protocols over TCP:

- **SMTP2**: sends a message to one or more registered users.
- **SMP**: authenticates a user and provides mailbox listing, reading, counting, and deletion.

The server listens on one configurable port and identifies the requested protocol after the client selects a session mode. A single `select()` event loop handles multiple TCP clients concurrently. Mailboxes are stored on disk as directories containing one text file per message.

## Contents

- [Project Structure](#project-structure)
- [Build and Run](#build-and-run)
- [Client Features](#client-features)
- [Protocol Design](#protocol-design)
- [Mailbox Storage](#mailbox-storage)
- [Limits and Edge Cases](#limits-and-edge-cases)
- [Implementation Notes](#implementation-notes)

## Project Structure

```text
Simple-Mail-TCP/
|-- smserver.c                 # Concurrent SimpleMail TCP server
|-- smclient.c                 # Interactive client
|-- users.txt                  # Registered usernames and passwords
|-- mailboxes/                 # Persistent mailbox directories
|   |-- alice/
|   |-- bob/
|   `-- ...
|-- Makefile                   # Build and cleanup commands
|-- CS39006_Mini_Project_2.pdf # Assignment statement
`-- README.md
```

## Build and Run

The project requires GCC, GNU Make, and a Linux or Linux-compatible environment such as WSL.

```bash
make
```

This creates `smserver` and `smclient`. To remove the executables:

```bash
make clean
```

Start the server first:

```bash
./smserver <port> users.txt
```

For example:

```bash
./smserver 9000 users.txt
```

In another terminal, start the interactive client:

```bash
./smclient <server_ip> <port>
```

Example:

```bash
./smclient 127.0.0.1 9000
```

The server must be started from the project directory so that it can locate `users.txt` and create the `mailboxes/` directory.

## Client Features

After connecting, the client provides:

```text
1. Send a mail
2. Check my mailbox
3. Quit
```

### Send a Mail

The client opens an SMTP2 session and collects:

1. Sender display name
2. One or more recipient usernames
3. Subject
4. Multi-line body, terminated by a line containing only `.`

Unknown recipients are rejected individually, while valid recipients continue to receive the message. SMTP2 does not require authentication, as specified by the assignment.

### Check the Mailbox

The client opens an SMP session and authenticates with a username and password. After successful authentication, the user can:

1. List all messages
2. Read a message by ID
3. Delete a message by ID
4. Log out

The client computes the authentication response using the password-plus-nonce DJB2 hash required by the assignment. The raw password is never sent to the server.

## Protocol Design

### Connection Handshake

The server sends:

```text
WELCOME SimpleMail v1.0
```

The client then selects one mode:

```text
MODE SEND
MODE RECV
```

The server responds with `OK` for a recognized mode. SMTP2 is selected for `MODE SEND`; SMP authentication begins after `MODE RECV`.

### SMTP2 Commands

| Command | Purpose |
| --- | --- |
| `FROM <display_name>` | Set the sender header |
| `TO <username>` | Add a registered recipient |
| `SUB <subject>` | Set the subject; an empty subject becomes `(no subject)` |
| `BODY` | Begin multi-line body transmission |
| `QUIT` | End the SMTP2 session |

The required command order is:

```text
FROM -> TO -> SUB -> BODY -> body lines -> . -> delivery
```

All SMTP2 commands and responses use CRLF line endings. Multi-line bodies use dot termination and dot-stuffing. After delivery, the client may compose another message or send `QUIT`.

### SMP Authentication and Commands

The server sends a random nonce:

```text
AUTH REQUIRED <nonce>
```

The client responds with:

```text
AUTH <username> <djb2(password + nonce)>
```

The server permits at most three failed authentication attempts. After authentication, the following commands are available:

| Command | Purpose |
| --- | --- |
| `LIST` | Display message IDs and header information |
| `READ <id>` | Display one complete message |
| `DELETE <id>` | Delete one message |
| `COUNT` | Return the current number of messages |
| `QUIT` | End the SMP session |

`LIST` and `READ` responses use dot termination. Lines beginning with `.` are dot-stuffed when transmitted.

## Mailbox Storage

Each registered user has a directory under `mailboxes/`:

```text
mailboxes/<username>/<message_id>.txt
mailboxes/<username>/.next_id
```

Stored messages contain the following headers followed by the body:

```text
From: <display_name>
To: <comma-separated recipients>
Subject: <subject>
Date: <YYYY-MM-DD HH:MM:SS>
--
<body>
```

Message IDs start at 1, increase monotonically, and are never reused, including after a message is deleted. The `.next_id` file preserves the next available ID between server runs.

## Limits and Edge Cases

- Maximum protocol line length: 512 bytes including CRLF.
- Maximum SMTP2 body size: 65,536 bytes after de-stuffing.
- Usernames are lowercase alphabetic strings with a maximum length of 20 characters.
- Passwords are case-sensitive alphanumeric strings with a maximum length of 30 characters.
- SMTP2 sends do not require authentication.
- SMP requires nonce-based authentication and allows three attempts.
- At least one valid recipient is required before an SMTP2 body is accepted.
- Unknown recipients return `ERR No such user`; valid recipients still receive the message.
- Out-of-sequence SMTP2 commands return `ERR Bad sequence`.
- Unknown SMP commands return `ERR Unknown command`.
- Missing or malformed user files cause the server to exit with an error.
- TCP input is buffered so partial reads are handled correctly.

## Implementation Notes

- The server uses one `select()` loop to monitor readable and writable sockets.
- Per-client output is queued and flushed when the socket is writable.
- Server log entries are timestamped as `[YYYY-MM-DD HH:MM:SS]`.
- Mailbox directories are created for registered users during server startup.
- The server responds with `BYE` before closing a client connection on `QUIT`.
- The implementation is designed to interoperate with other clients and servers that follow the SMTP2 and SMP specification.
