// Standard library HTTP peer and fixed-concurrency load generator.
package main

import (
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"unsafe"
)

var payload = "0123456789abcdef0123456789abcdef"

func check(err error) {
	if err != nil {
		log.Fatal(err)
	}
}

func number(text string) int {
	n, err := strconv.Atoi(text)
	check(err)
	if n < 1 {
		log.Fatal("invalid count")
	}
	return n
}

func protocols(version int) *http.Protocols {
	p := new(http.Protocols)
	p.SetHTTP1(version == 1)
	p.SetUnencryptedHTTP2(version == 2)
	return p
}

func server(version, lanes, requests int) {
	var completed atomic.Int64
	var accepted atomic.Int64
	srv := &http.Server{
		Protocols: protocols(version),
		ConnState: func(_ net.Conn, state http.ConnState) {
			if state == http.StateNew {
				accepted.Add(1)
			}
		},
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if r.ProtoMajor != version || r.Method != "GET" || r.RequestURI != "/bench" {
				log.Fatal("bad request")
			}
			w.Header()["Date"] = nil
			w.Header().Set("Content-Type", "text/plain; charset=utf-8")
			_, err := io.WriteString(w, payload)
			check(err)
			completed.Add(1)
		}),
	}
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	check(err)
	go func() { check(srv.Serve(listener)) }()
	fmt.Println(listener.Addr().(*net.TCPAddr).Port)
	var done string
	_, err = fmt.Scanln(&done)
	check(err)
	if done != "done" || accepted.Load() != int64(lanes) || completed.Load() != int64(requests) {
		log.Fatalf("got %d connections, %d requests", accepted.Load(), completed.Load())
	}
}

// Go's Windows time.Now can quantize fast loopback samples to zero.
// Use the same high-resolution counter as the C++ and .NET peers.
var kernel = syscall.NewLazyDLL("kernel32.dll")
var counter = kernel.NewProc("QueryPerformanceCounter")

func ticks(proc *syscall.LazyProc) int64 {
	var value int64
	ok, _, err := proc.Call(uintptr(unsafe.Pointer(&value)))
	if ok == 0 {
		log.Fatal(err)
	}
	return value
}

func get(client *http.Client, url string, version int, buffer []byte) {
	req, err := http.NewRequest("GET", url, nil)
	check(err)
	req.Header.Set("User-Agent", "")
	req.Header.Set("Accept", "*/*")
	res, err := client.Do(req)
	check(err)
	if res.StatusCode != 200 || res.ProtoMajor != version {
		log.Fatal("bad response")
	}
	if buffer != nil {
		offset := 0
		for {
			n, err := res.Body.Read(buffer)
			if n > len(payload)-offset || string(buffer[:n]) != payload[offset:offset+n] {
				log.Fatal("bad streamed bytes")
			}
			offset += n
			if err == io.EOF {
				break
			}
			check(err)
		}
		if offset != len(payload) {
			log.Fatal("short stream")
		}
	} else {
		body, err := io.ReadAll(res.Body)
		check(err)
		if string(body) != payload {
			log.Fatal("bad body")
		}
	}
	check(res.Body.Close())
}

func batch(port string, warmup, count int) {
	const width = 16
	client := &http.Client{Transport: &http.Transport{Protocols: protocols(2), DisableCompression: true, MaxConnsPerHost: 1}}
	defer client.CloseIdleConnections()
	url := "http://127.0.0.1:" + port + "/bench"
	frequency := float64(ticks(kernel.NewProc("QueryPerformanceFrequency")))
	samples := make([]int64, count)
	var begin int64
	for i := -warmup; i < count; i++ {
		before := ticks(counter)
		if i == 0 {
			begin = before
		}
		var wave sync.WaitGroup
		wave.Add(width)
		for range width {
			go func() {
				defer wave.Done()
				get(client, url, 2, nil)
			}()
		}
		wave.Wait()
		if i >= 0 {
			samples[i] = ticks(counter) - before
		}
	}
	elapsed := float64(ticks(counter)-begin) / frequency
	sort.Slice(samples, func(i, j int) bool { return samples[i] < samples[j] })
	fmt.Printf("%.2f %.2f %.2f\n", float64(count*width)/elapsed, float64(samples[count/2-1])*1e6/frequency, float64(samples[count*99/100-1])*1e6/frequency)
}

func load(version, warmup, count int, ports []string) {
	scheme := "http://"
	var secure *tls.Config
	wire := protocols(version)
	streaming := len(os.Args) == 9 && os.Args[8] == "stream"
	if len(os.Args) == 8 || streaming {
		payload = strings.Repeat(payload, number(os.Args[6])/len(payload))
		if os.Args[7] != "-" {
			ca, err := os.ReadFile(os.Args[7])
			check(err)
			pool := x509.NewCertPool()
			if !pool.AppendCertsFromPEM(ca) {
				log.Fatal("invalid CA")
			}
			secure = &tls.Config{RootCAs: pool}
			scheme = "https://"
			wire.SetUnencryptedHTTP2(false)
			wire.SetHTTP2(version == 2)
		}
	}
	var ready, finished, closed sync.WaitGroup
	ready.Add(len(ports))
	finished.Add(len(ports))
	closed.Add(len(ports))
	start, stop := make(chan struct{}), make(chan struct{})
	frequency := float64(ticks(kernel.NewProc("QueryPerformanceFrequency")))
	samples := make([]int64, len(ports)*count)
	for lane, port := range ports {
		go func() {
			defer closed.Done()
			client := &http.Client{Transport: &http.Transport{Protocols: wire, TLSClientConfig: secure, DisableCompression: true}}
			defer client.CloseIdleConnections()
			url := scheme + "127.0.0.1:" + port + "/bench"
			var buffer []byte
			if streaming {
				buffer = make([]byte, 64*1024)
			}
			for i := -warmup; i < count; i++ {
				if i == 0 {
					ready.Done()
					<-start
				}
				before := ticks(counter)
				get(client, url, version, buffer)
				if i >= 0 {
					samples[lane*count+i] = ticks(counter) - before
				}
			}
			finished.Done()
			<-stop
		}()
	}
	ready.Wait()
	begin := ticks(counter)
	close(start)
	finished.Wait()
	elapsed := float64(ticks(counter)-begin) / frequency
	close(stop)
	closed.Wait()
	sort.Slice(samples, func(i, j int) bool { return samples[i] < samples[j] })
	n := len(samples)
	fmt.Printf("%.2f %.2f %.2f\n", float64(n)/elapsed, float64(samples[n/2-1])*1e6/frequency, float64(samples[n*99/100-1])*1e6/frequency)
}

func main() {
	version, warmup, count := number(os.Args[2]), number(os.Args[4]), number(os.Args[5])
	if os.Args[1] == "batch" {
		batch(os.Args[3], warmup, count)
	} else if os.Args[1] == "server" {
		lanes := number(os.Args[3])
		server(version, lanes, lanes*(warmup+count))
	} else {
		load(version, warmup, count, strings.Split(os.Args[3], ","))
	}
}
