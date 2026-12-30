# HTTP Hello

A small server with a named route, and a client to call it.

1. Build with `-DWEAVE_MODULES=http -DWEAVE_BUILD_EXAMPLES=ON`.
2. Run `http_server`. It listens on 127.0.0.1:8080.
3. In another terminal, run `http_client`.

To try the named route, or any other URL:

```sh
http_client http://127.0.0.1:8080/hello/Alex
```

See the [HTTP overview](../../README.md) for HTTPS and HTTP/2.
