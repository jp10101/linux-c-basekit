# Security

Please report security issues privately to the repository owner instead of
opening a public issue.

The frame parser treats all input as untrusted. Applications must choose a
realistic maximum payload size and disconnect or reset their protocol state
after malformed input. The library does not provide authentication,
authorization, encryption, or message integrity; add TLS and protocol-level
authorization where required.
