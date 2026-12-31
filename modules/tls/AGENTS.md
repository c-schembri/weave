# TLS Rules

Read the [general rules](../../AGENTS.md) first. Weave uses OpenSSL and requires a supported, patched version.

## Streams

- Verify the peer and hostname by default. Only an authenticated close_notify counts as EOF.
- Serialize engine calls and keep write buffers through retries.
- Never hold the transport send gate while waiting for input. A read with no outgoing records must not wait for
  an unrelated send, because that send may need the read to finish.
- Writes and shutdown always join the send gate. An empty output BIO doesn't prove records reached the network.
- Cancellation after TLS state advances ends the stream. Drain before destroying it.
- Shutdown sends records, so it is asynchronous, unlike a TCP half-close.

## Credentials And Verification

- Credentials are immutable snapshots. Mutual TLS needs explicit client trust. Enforce the configured CRL and
  OCSP policy, and bound handshakes and buffers.
- Only explicit `TlsVerification` certificate/none, or PostgreSQL's weak TLS modes, relax verification. Never
  infer it from a failure or the environment.
- Verification `none` rejects revocation, OCSP and resumption rather than pretending to enforce them. Never
  export an unverified peer as an identity. Report encryption, certificate and hostname checks separately.
- Required ALPN is set per handshake: the client offers only that label, and both sides check it before
  application data.
- ALPN and SNI policy live on the SSL object, not in shared credentials. Turning SNI off hides the name but never
  relaxes certificate checks. Snapshot the policy for PostgreSQL cancellation before its Task first suspends.

## Sessions

- Sessions are opt-in, tied to name, credentials, ALPN and SNI, limited in lifetime and used once. Reject a
  mismatch before using one up. Resumed handshakes check certificates again.
- Don't combine enforced OCSP with resumption unless fresh evidence is defined. No early data.
- Clearing the cache doesn't revoke stateless tickets. Rotate credentials for that.

## Secrets

- Key logging is explicit, synchronous and append-only, to a regular file only its owner can access. Never read
  `SSLKEYLOGFILE` from the environment, export the path, or ignore a write failure. Keep the file open through
  concurrent handshakes and stream destruction.
- Wipe owned key passphrases on every path, including failed setup. This can't clear callers' copies, allocator
  history or library temporaries, so don't claim it does.
- Passphrase providers own a const noexcept callable, and run only when an encrypted key asks. Copies share it
  without a lock. Never keep the passphrase or a provider pointer in finished credentials, shorten a secret, or
  fall back to stdin. A failed Result stays failed even if its error code is zero.
