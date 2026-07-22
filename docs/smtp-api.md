# SMTP Client API

Import `conflux.net.smtp` and link `conflux::smtp`. The client is a move-only,
blocking SMTP transport in `conflux::smtp`; it closes its socket and TLS state
on destruction.

## Connection and greeting

```cpp
SmtpClient client;
client.set_timeout(30);
client.set_resolver(resolver); // optional non-owning Resolver pointer

bool connected = client.connect("mail.example", 25);
auto greeting = client.ehlo("client.example");
```

`connect` opens plain TCP and requires a `220` greeting. `connect_tls` performs
implicit TLS before reading the greeting. Peer verification is enabled by
default for TLS connections; disabling it is an explicit caller decision.
`starttls(host)` requires STARTTLS in the most recent EHLO capabilities and a
`220` upgrade response. Send EHLO again after a successful upgrade before
authentication or mail submission.

`ehlo` and `helo` return `std::optional<SmtpReply>`. A reply contains the numeric
code and joined multiline text. Transport, timeout, malformed-reply, and
unexpected-code failures are reported as `false` or `nullopt`; this surface does
not retain a structured last error.

## Authentication and delivery

The client supports `auth_plain(user, pass)` and
`auth_login(user, pass)`. Applications should authenticate only after TLS unless
the surrounding transport is already trusted.

Messages may be submitted one command at a time with `mail_from`, `rcpt_to`, and
`data`, or through:

```cpp
SmtpEnvelope envelope{
    .from = "sender@example.test",
    .to = {"recipient@example.test"},
    .data = "Subject: hello\r\n\r\nbody\r\n",
};

bool sent = client.send(envelope);
bool closed_cleanly = client.quit();
```

Every EHLO, HELO, MAIL FROM, and RCPT TO argument is validated before bytes are
written. Arguments must be non-empty printable ASCII tokens; CR, LF, NUL,
whitespace, and angle brackets are rejected locally. Pass mailbox addresses
without surrounding `<` and `>` because the client supplies the SMTP envelope
delimiters.

DATA input should use CRLF line endings. The client dot-stuffs dots at the start
of CRLF-delimited lines, ensures the payload ends in CRLF, and appends the SMTP
terminator. A CRLF-delimited body line containing only `.` is therefore sent as
`..` and cannot terminate the message early.
