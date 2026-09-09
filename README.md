###SimpleMail (SMTP2 + SMP)

Name : Thota Rithvik
Roll No. : 23CS10072

Build
- make

Run
- ./smserver <port> users.txt
- ./smclient <server_ip> <port>

Design notes
- The server uses a single select() loop to handle multiple clients concurrently.
- Each mailbox is a directory in mailboxes/<username> and messages are stored as N.txt files.
- Message IDs are monotonic and never reused. The server persists the next ID in mailboxes/<username>/.next_id (falls back to scanning on first run).
- Both protocols use CRLF line endings on the wire and dot-termination for multi-line content.
- Server output is queued per client in a fixed-size buffer and flushed on writable sockets.
- The server and client adhere to the protocol spec so they interoperate with other correct implementations.

Assumptions and edge cases
- Max line length is 512 bytes including CRLF. If a client sends a longer line, the server closes the connection.
- Max SMTP2 body size is 65536 bytes after de-stuffing; larger bodies are rejected.
- SMTP2 send does not require authentication (per spec). SMP requires AUTH with a nonce and 3 attempts.
- Empty subject lines are accepted and stored as "(no subject)".
- Out-of-sequence SMTP2 commands return ERR Bad sequence.
- Unknown users in TO return ERR No such user; delivery proceeds for valid recipients.
- For SMTP2 body dot-stuffing, the server removes one leading dot from any line starting with '.'.
- For SMP READ, the server dot-stuffs any line starting with a dot and always terminates with a single dot line.
- LIST output is derived from the stored headers (From, Subject, Date). If parsing fails, fields may be empty.
- The server and client use buffered line parsing to tolerate partial reads on TCP streams.
