# TLS Echo Server

`server.cpp` accepts TCP connections, adds TLS and echoes what it receives.

You need OpenSSL 3.5+ and your own PEM certificate chain and private key:

```sh
cmake --preset windows-tls -DOPENSSL_ROOT_DIR=C:/Libraries/openssl
cmake --build --preset tls-release --parallel 4
./build/windows-tls/Release/tls_echo_server.exe certificate.pem key.pem 8443
```

If the certificate comes from a private CA, configure the client to trust that CA.

It runs on one thread. Using a Runtime instead doesn't change the TLS code. See the [TLS guide](../../README.md).
