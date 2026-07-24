# Security

Please report security issues privately to the repository owner instead of
opening a public issue.

The frame parser treats all input as untrusted. Applications must choose a
realistic maximum payload size and disconnect or reset their protocol state
after malformed input. The library does not provide authentication,
authorization, encryption, or message integrity; add TLS and protocol-level
authorization where required.

Ring-buffer reservations must be bounded using an application-level maximum
record size. A producer must never write past the returned `reserved_size`, and
consumers must not retain or modify a span after releasing it.
