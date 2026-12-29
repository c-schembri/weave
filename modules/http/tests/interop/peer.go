// Independent local HTTP peer. Built only for the opt-in interop test.
package main

import (
	"bytes"
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"io"
	"log"
	"mime/multipart"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"time"
)

func check(err error) {
	if err != nil {
		log.Fatal(err)
	}
}

func main() {
	tlsOn, h2 := os.Args[1] == "https", os.Args[2] == "2"
	directory := os.Args[3]
	protocols := new(http.Protocols)
	protocols.SetHTTP1(!h2)
	protocols.SetHTTP2(tlsOn && h2)
	protocols.SetUnencryptedHTTP2(!tlsOn && h2)
	payload := bytes.Repeat([]byte{'a', 0, 'z'}, 50000)
	server := &http.Server{Protocols: protocols, Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if (r.ProtoMajor == 2) != h2 || r.Method != "GET" || r.RequestURI != "/download?q=1" {
			log.Fatal("unexpected request")
		}
		w.Header().Add("Set-Cookie", "a=b")
		w.Header().Add("Set-Cookie", "c=d")
		w.WriteHeader(201)
		w.(http.Flusher).Flush()
		_, err := w.Write(payload)
		check(err)
	})}
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	check(err)
	go func() {
		if tlsOn {
			check(server.ServeTLS(listener, filepath.Join(directory, "server.pem"), filepath.Join(directory, "key.pem")))
		} else {
			check(server.Serve(listener))
		}
	}()
	fmt.Println(listener.Addr().(*net.TCPAddr).Port)
	// Run the reverse direction only after Weave has finished its download.
	var ready string
	_, err = fmt.Scanln(&ready)
	check(err)
	if ready != "ready" {
		log.Fatal("missing ready signal")
	}
	pool := x509.NewCertPool()
	ca, err := os.ReadFile(filepath.Join(directory, "ca.pem"))
	check(err)
	if !pool.AppendCertsFromPEM(ca) {
		log.Fatal("invalid CA")
	}
	client := &http.Client{Timeout: 5 * time.Second, Transport: &http.Transport{
		Protocols: protocols, TLSClientConfig: &tls.Config{RootCAs: pool},
	}}
	defer client.CloseIdleConnections()

	var form bytes.Buffer
	writer := multipart.NewWriter(&form)
	file, err := writer.CreateFormFile("upload", "test.bin")
	check(err)
	_, err = file.Write(payload)
	check(err)
	check(writer.Close())
	res, err := client.Post(os.Args[1]+"://127.0.0.1:"+os.Args[4]+"/echo", writer.FormDataContentType(), &form)
	check(err)
	body, err := io.ReadAll(res.Body)
	check(err)
	check(res.Body.Close())
	if res.StatusCode != 200 || (res.ProtoMajor == 2) != h2 || !bytes.Equal(payload, body) {
		log.Fatal("unexpected response")
	}
}
