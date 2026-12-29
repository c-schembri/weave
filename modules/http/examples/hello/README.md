# HTTP hello

Build with `WEAVE_MODULES=http` and `WEAVE_BUILD_EXAMPLES=ON`. Run
`http_server`, then run `http_client` in another terminal. The server binds
only to 127.0.0.1:8080. The client requests `/hello` by default; pass an
absolute HTTP or HTTPS URL to change the destination. For example,
`http_client http://127.0.0.1:8080/hello/Alex` exercises a named route parameter.

The local example uses HTTP/1.1. For HTTP/2 and TLS policy see the
[HTTP guide](../../README.md).
