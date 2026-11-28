package phase1_test

import (
	"bufio"
	"bytes"
	"crypto/ecdh"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"regexp"
	"strings"
	"testing"
	"time"
)

func TestNativeEncryptedDispatcher(t *testing.T) {
	binary := os.Getenv("UXAIR_NATIVE_VIDEO_TEST")
	if binary == "" {
		t.Skip("set UXAIR_NATIVE_VIDEO_TEST to the native dispatcher fixture")
	}
	command := exec.Command(binary, "--encrypted-fixture")
	input, err := command.StdinPipe()
	must(t, err)
	output, err := command.StdoutPipe()
	must(t, err)
	var diagnostics bytes.Buffer
	command.Stderr = &diagnostics
	must(t, command.Start())
	t.Cleanup(func() {
		command.Process.Kill()
		command.Wait()
		if t.Failed() {
			t.Log(diagnostics.String())
		}
	})
	ready := make(chan string, 1)
	progress := make(chan string, 1)
	go func() {
		scanner := bufio.NewScanner(output)
		for scanner.Scan() {
			if strings.HasPrefix(scanner.Text(), "UXAIR_PORT=") {
				ready <- scanner.Text()
			} else if strings.HasPrefix(scanner.Text(), "UXAIR_STEP=") {
				progress <- scanner.Text()
			}
		}
	}()
	var port int
	select {
	case line := <-ready:
		if _, err := fmt.Sscanf(line, "UXAIR_PORT=%d", &port); err != nil || port <= 0 || port > 65535 {
			t.Fatal("invalid native fixture port")
		}
	case <-time.After(15 * time.Second):
		t.Fatal("native receiver did not open its listener")
	}
	address := &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1), Port: port}
	dial := func() *net.TCPConn {
		s, err := net.DialTCP("tcp4", nil, address)
		must(t, err)
		t.Cleanup(func() { s.Close() })
		must(t, s.SetDeadline(time.Now().Add(25*time.Second)))
		return s
	}
	raop := dial()
	raopWire := bufio.NewReader(raop)
	raopOptions := func(cseq int) {
		_, err := fmt.Fprintf(raop, "OPTIONS * RTSP/1.0\r\nCSeq: %d\r\n\r\n", cseq)
		must(t, err)
		line, err := raopWire.ReadString('\n')
		must(t, err)
		if !strings.HasPrefix(line, "RTSP/1.0 200 ") {
			t.Fatal("RAOP control stopped working")
		}
		sawSequence := false
		for {
			line, err := raopWire.ReadString('\n')
			must(t, err)
			if line == "\r\n" {
				break
			}
			sawSequence = sawSequence || line == fmt.Sprintf("CSeq: %d\r\n", cseq)
		}
		if !sawSequence {
			t.Fatal("RAOP reply lost CSeq")
		}
	}
	raopOptions(1)

	signing := ed25519.NewKeyFromSeed(bytes.Repeat([]byte{0x42}, ed25519.SeedSize))
	pairedPeer := func(key ed25519.PrivateKey) *peer {
		s := dial()
		p := &peer{harness: &harness{signingKey: key}, t: t, socket: s, wire: bufio.NewReader(s)}
		p.peerKey = p.post("/pair-setup", make([]byte, 32))
		t.Cleanup(func() { clear(p.secret) })
		return p
	}
	makePeer := func() *peer { return pairedPeer(signing) }
	checkReply := func(reader *bufio.Reader, code int) []byte {
		resp, err := http.ReadResponse(reader, nil)
		must(t, err)
		body, err := io.ReadAll(resp.Body)
		resp.Body.Close()
		must(t, err)
		if resp.StatusCode != code {
			t.Fatalf("got HTTP %d, want %d", resp.StatusCode, code)
		}
		return body
	}
	encryptedReply := func(p *peer, code int) []byte {
		reply, err := p.rx.Read(p.wire)
		must(t, err)
		return checkReply(bufio.NewReader(bytes.NewReader(reply)), code)
	}
	writeQuery := func(p *peer, request string, code int) []byte {
		p.write(p.seal(request))
		return encryptedReply(p, code)
	}
	step := func(action string) {
		t.Helper()
		_, err := io.WriteString(input, action)
		must(t, err)
		select {
		case got := <-progress:
			if got != "UXAIR_STEP="+action {
				t.Fatal("unexpected simulated backend transition")
			}
		case <-time.After(8 * time.Second):
			t.Fatal("simulated backend did not receive command")
		}
	}
	readEvent := func(p *peer, state string) {
		t.Helper()
		wire, err := p.rx.Read(p.wire)
		must(t, err)
		req, err := http.ReadRequest(bufio.NewReader(bytes.NewReader(wire)))
		must(t, err)
		body, err := io.ReadAll(req.Body)
		must(t, err)
		req.Body.Close()
		if req.Method != "POST" || req.URL.Path != "/event" || req.Header.Get("X-Apple-Session-ID") != testSession ||
			!bytes.Contains(body, []byte("<key>state</key><string>"+state+"</string>")) ||
			!bytes.Contains(body, []byte("<key>sessionID</key><integer>1</integer>")) {
			t.Fatalf("unexpected encrypted reverse event for %s", state)
		}
	}
	event := func(p *peer, state string) {
		readEvent(p, state)
		if state == "loading" {
			p.write(p.seal("HTT"))
			p.write(p.seal("P/1.1 200 OK\r\nX-Apple-Ses"))
			time.Sleep(75 * time.Millisecond)
			p.write(p.seal("sion-ID: " + testSession + "\r\n\r\n"))
		} else {
			p.write(p.seal("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"))
		}
	}
	requireClosed := func(p *peer) {
		_, err := p.wire.ReadByte()
		if err != io.EOF {
			t.Fatalf("expected a closed encrypted socket without extra response, got %v", err)
		}
	}

	a, b := makePeer(), makePeer()
	// The B7 trace uses RTSP for both video proofs, with PD and the session
	// header and no CSeq. The same socket then carries HTTP video setup.
	a.pairProtocol = "RTSP/1.0"
	a.pair()
	a.write([]byte("GET /server-info HTTP/1.1\r\nHost: localhost\r\nX-Apple-Session-ID: " + testSession + "\r\n\r\n"))
	if !bytes.Contains(checkReply(a.wire, 200), []byte("<key>features</key>")) {
		t.Fatal("no server-info after Safari-style Pair-Verify")
	}
	a.exchangeSAP()
	b.completeSAP()
	envelope := a.envelope(randomMaterial(t))
	b.write(post("/fp-setup2", envelope[:]))
	checkReply(b.wire, 400)
	requireClosed(b)
	// One send crosses the plaintext acknowledgment boundary and includes the
	// next record. Its HTTP message completes in a second authenticated record.
	first := a.seal(query[:19])
	a.write(append(post("/fp-setup2", envelope[:]), first[:7]...))
	a.acknowledgment()
	a.write(append(first[7:], a.seal(query[19:]+query)...))
	for range 2 {
		body := encryptedReply(a, 200)
		if !bytes.Contains(body, []byte("<key>readyToPlay</key><false/>")) {
			t.Fatal("native playback handler did not report idle")
		}
	}
	if !bytes.Contains(writeQuery(a, "GET /server-info HTTP/1.1\r\n\r\n", 200), []byte("<key>features</key>")) {
		t.Fatal("did not receive native server-info")
	}
	property, err := hex.DecodeString("62706c6973743030d101025576616c756508080b110000000000000101000000000000000300000000000000000000000000000012")
	must(t, err)
	propertyRequest := fmt.Sprintf("PUT /setProperty?isInterestedInDateRange HTTP/1.1\r\nContent-Type: application/x-apple-binary-plist\r\nContent-Length: %d\r\n\r\n", len(property))
	if body := writeQuery(a, propertyRequest+string(property), 200); !bytes.HasPrefix(body, []byte("bplist00")) {
		t.Fatal("did not receive native property response")
	}
	writeQuery(a, "GET /playback-info HTTP/1.1\r\nX-Apple-Session-ID: different-identity\r\n\r\n", 409)
	writeQuery(a, "POST /reverse HTTP/1.1\r\nUpgrade: PTTH/1.0\r\n\r\n", 400)
	writeQuery(a, "POST /play HTTP/1.1\r\n\r\n", 400)
	playText := func(location string, code int) {
		body := "Content-Location: " + location + "\r\n"
		writeQuery(a, fmt.Sprintf("POST /play HTTP/1.1\r\nContent-Type: text/parameters\r\nContent-Length: %d\r\n\r\n%s", len(body), body), code)
	}
	playText("http://192.168.1.4/hidden.m3u8", 400)
	playText("mlhls://private-resource", 415)
	play, err := hex.DecodeString("62706c6973743030d80102030405060708090a0b0c0d0e0f105f1010436f6e74656e742d4c6f636174696f6e5e53746172742d506f736974696f6e5f101653746172742d506f736974696f6e2d5365636f6e64735f1012582d4170706c652d53657373696f6e2d4944596d656469615479706554726174655a73747265616d5479706554757569645f103b68747470733a2f2f6d656469612e6578616d706c652f636f6e74726f6c2e6d3375383f746f6b656e3d707269766174652d6e61746976652d75726c230000000000000000233ff80000000000005f1029746573742d73657373696f6e2d69642d73686f756c642d6e6f742d6170706561722d696e2d6c6f67735466696c65233ff000000000000010015f10107068617365332d746573742d6974656d00080019002c003b00540069007300780083008800c600cf00d801040109011201140000000000000201000000000000001100000000000000000000000000000127")
	must(t, err)
	plistRequest := func(method, path string, body []byte) string {
		return fmt.Sprintf("%s %s HTTP/1.1\r\nContent-Type: application/x-apple-binary-plist\r\nContent-Length: %d\r\n\r\n%s", method, path, len(body), body)
	}
	reverse := "POST /reverse HTTP/1.1\r\nConnection: keep-alive, Upgrade\r\nUpgrade: PTTH/1.0\r\n\r\n"
	reversePeer := makePeer()
	reversePeer.upgrade()
	writeQuery(reversePeer, reverse, 101)
	playRequest := plistRequest("POST", "/play", play)
	step("u")
	writeQuery(a, playRequest, 409)
	step("j")
	writeQuery(a, playRequest, 409)
	step("l")
	step("b")
	writeQuery(a, playRequest, 409)
	step("i")
	step("v")
	writeQuery(a, playRequest, 409)
	step("n")
	writeQuery(a, playRequest, 200)
	event(reversePeer, "loading")
	if body := writeQuery(a, query, 200); !bytes.Contains(body, []byte("<key>readyToPlay</key><false/>")) {
		t.Fatal("admission was reported as rendered playback")
	}
	other := pairedPeer(ed25519.NewKeyFromSeed(bytes.Repeat([]byte{0x43}, ed25519.SeedSize)))
	other.upgrade()
	writeQuery(other, "POST /stop HTTP/1.1\r\n\r\n", 409)
	writeQuery(other, reverse, 409)
	other.socket.Close()
	writeQuery(a, "POST /scrub?position=1.5 HTTP/1.1\r\n\r\n", 200)
	step("p")
	step("y")
	if body := writeQuery(a, query, 200); !bytes.Contains(body, []byte("<key>loadedTimeRanges</key><array><dict>")) ||
		!bytes.Contains(body, []byte("<key>rate</key><real>1</real>")) {
		t.Fatal("native playback state omitted the ready backend rate or accepted range")
	}
	readEvent(reversePeer, "playing")
	reversePeer.write(reversePeer.seal("HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx"))
	requireClosed(reversePeer)
	reversePeer = makePeer()
	reversePeer.upgrade()
	writeQuery(reversePeer, reverse, 101)
	readEvent(reversePeer, "playing")
	reversePeer.write(reversePeer.seal("HTTP/1.1 INVALID\r\n\r\n"))
	requireClosed(reversePeer)
	reversePeer = makePeer()
	reversePeer.upgrade()
	writeQuery(reversePeer, reverse, 101)
	readEvent(reversePeer, "playing")
	var split strings.Builder
	split.WriteString("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n")
	for i := 0; i < 9; i++ {
		fmt.Fprintf(&split, "X-Unit-%d: %s\r\n", i, strings.Repeat("a", 510))
	}
	split.WriteString("\r\n")
	var fragmented []byte
	for _, b := range split.String() {
		fragmented = append(fragmented, reversePeer.seal(string(b))...)
	}
	reversePeer.write(fragmented)
	ack := "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"
	reversePeer.write(reversePeer.seal(ack + ack))
	// A second, fragmented idle reply must drain before the next event.
	reversePeer.write(reversePeer.seal("HTTP/1.1 200 OK\r\nContent-"))
	writeQuery(a, "POST /rate?value=0 HTTP/1.1\r\n\r\n", 200)
	step("a")
	reversePeer.write(reversePeer.seal("Length: 0\r\n\r\n"))
	event(reversePeer, "paused")
	if body := writeQuery(a, query, 200); !bytes.Contains(body, []byte("<key>rate</key><real>0</real>")) ||
		!bytes.Contains(body, []byte("<key>readyToPlay</key><true/>")) {
		t.Fatal("native playback state lost paused readiness")
	}
	writeQuery(a, "POST /rate?value=1 HTTP/1.1\r\n\r\n", 200)
	step("r")
	readEvent(reversePeer, "playing")
	firstAck, extraAck := reversePeer.seal(ack), reversePeer.seal(ack)
	reversePeer.write(append(firstAck, extraAck...))
	// A real RAOP TEARDOWN and UI-side RAOP reset leave encrypted
	// playback and reverse channels usable.
	teardown, err := hex.DecodeString("62706c6973743030d0080000000000000101000000000000000100000000000000000000000000000009")
	must(t, err)
	_, err = fmt.Fprintf(raop, "TEARDOWN * RTSP/1.0\r\nCSeq: 2\r\nContent-Type: application/x-apple-binary-plist\r\nContent-Length: %d\r\n\r\n%s", len(teardown), teardown)
	must(t, err)
	for first := true; ; first = false {
		line, err := raopWire.ReadString('\n')
		must(t, err)
		if first && !strings.HasPrefix(line, "RTSP/1.0 200 ") {
			t.Fatal("RAOP TEARDOWN failed")
		}
		if line == "\r\n" {
			break
		}
	}
	step("q")
	_, err = raopWire.ReadByte()
	if err != io.EOF {
		t.Fatalf("RAOP-only reset left the transport open: %v", err)
	}
	raop = dial()
	raopWire = bufio.NewReader(raop)
	if body := writeQuery(a, query, 200); !bytes.Contains(body, []byte("<key>rate</key><real>1</real>")) {
		t.Fatal("RAOP teardown disturbed Direct Video")
	}
	rebound := makePeer()
	rebound.upgrade()
	a.socket.Close()
	time.Sleep(150 * time.Millisecond)
	writeQuery(rebound, "POST /rate?value=7 HTTP/1.1\r\n\r\n", 400)
	writeQuery(rebound, "POST /rate?value=0 HTTP/1.1\r\n\r\n", 200)
	a = rebound
	step("a")
	event(reversePeer, "paused")
	writeQuery(a, "POST /rate?value=1 HTTP/1.1\r\n\r\n", 200)
	step("r")
	event(reversePeer, "playing")
	writeQuery(a, playRequest, 200)
	item, err := hex.DecodeString("62706c6973743030d1010254757569645f10107068617365332d746573742d6974656d080b100000000000000101000000000000000300000000000000000000000000000023")
	must(t, err)
	writeQuery(a, plistRequest("POST", "/scrub?position=3", item), 200)
	writeQuery(a, plistRequest("POST", "/scrub?position=4", item), 200)
	writeQuery(a, plistRequest("POST", "/scrub?position=4", item), 200)
	step("s")
	if body := writeQuery(a, "GET /scrub HTTP/1.1\r\n\r\n", 200); !bytes.Contains(body, []byte("position: 4")) {
		t.Fatal("seek position was not published")
	}
	b = makePeer()
	b.upgrade()
	nextItem := bytes.Replace(play, []byte("phase3-test-item"), []byte("phase3-next-item"), 1)
	reversePeer.write(reversePeer.seal(ack))
	writeQuery(b, plistRequest("POST", "/play", nextItem), 200)
	event(reversePeer, "loading")
	writeQuery(a, "POST /stop HTTP/1.1\r\n\r\n", 409)
	writeQuery(a, playRequest, 409)
	a.socket.Close()
	a = b
	writeQuery(a, plistRequest("POST", "/scrub?position=3", item), 409)
	writeQuery(a, "POST /scrub?position=3 HTTP/1.1\r\n\r\n", 200)
	writeQuery(a, "POST /scrub?position=2.5 HTTP/1.1\r\n\r\n", 200)
	writeQuery(a, "POST /rate?value=0 HTTP/1.1\r\n\r\n", 200)
	step("h")
	event(reversePeer, "paused")
	writeQuery(a, "POST /rate?value=1 HTTP/1.1\r\n\r\n", 200)
	step("r")
	event(reversePeer, "playing")
	remove := func(uuid string) string {
		body := fmt.Sprintf(`<plist version="1.0"><dict><key>type</key><string>playlistRemove</string><key>params</key><dict><key>item</key><dict><key>uuid</key><string>%s</string></dict></dict></dict></plist>`, uuid)
		return fmt.Sprintf("POST /action HTTP/1.1\r\nContent-Type: text/x-apple-plist+xml\r\nContent-Length: %d\r\n\r\n%s", len(body), body)
	}
	writeQuery(a, remove("phase3-test-item"), 409)
	writeQuery(a, "POST /rate?value=0 HTTP/1.1\r\n\r\n", 200)
	step("a")
	event(reversePeer, "paused")
	writeQuery(a, remove("phase3-next-item"), 200)
	step("m")
	event(reversePeer, "stopped")
	writeQuery(a, playRequest, 200)
	event(reversePeer, "loading")
	step("f")
	event(reversePeer, "stopped")
	writeQuery(a, query, 503)
	writeQuery(a, playRequest, 200)
	event(reversePeer, "loading")
	step("p")
	event(reversePeer, "playing")
	writeQuery(a, "POST /stop HTTP/1.1\r\n\r\n", 200)
	step("t")
	event(reversePeer, "stopped")
	reversePeer.socket.Close()
	writeQuery(a, "GET /secret-native-endpoint?token=private-native-query HTTP/1.1\r\n\r\n", 501)
	replay := a.seal(query)
	a.write(replay)
	encryptedReply(a, 200)
	a.write(replay)
	requireClosed(a)
	raopOptions(2)

	x, y := makePeer(), makePeer()
	x.pairProtocol, y.pairProtocol = "RTSP/1.0", "RTSP/1.0"
	ephemeral, err := ecdh.X25519().GenerateKey(rand.Reader)
	must(t, err)
	proof := x.challengeWith(ephemeral)
	y.challengeWith(ephemeral)
	y.write(y.pairRequest("1", proof))
	y.readRTSPPairReply(470)
	requireClosed(y)
	x.socket.Close()

	badSignature := makePeer()
	badSignature.pairProtocol = "RTSP/1.0"
	proof = badSignature.challenge()
	proof[4] ^= 1
	badSignature.write(badSignature.pairRequest("1", proof))
	badSignature.readRTSPPairReply(470)
	requireClosed(badSignature)

	malformed := makePeer()
	malformed.pairProtocol = "RTSP/1.0"
	malformed.write(malformed.pairRequest("1", []byte{1, 0, 0, 0}))
	malformed.readRTSPPairReply(400)
	requireClosed(malformed)

	unsupported := makePeer()
	unsupported.pairProtocol = "RTSP/1.0"
	unsupported.write(unsupported.pairRequest("2", unsupported.pairOpening(ephemeral.PublicKey().Bytes())))
	unsupported.readRTSPPairReply(400)
	requireClosed(unsupported)

	bad := makePeer()
	bad.upgrade()
	bad.write(bad.seal("GET /playback-info HTTP/1.1\r\nContent-Length: 0\r\nContent-Length: 1\r\n\r\n"))
	requireClosed(bad)
	plain := makePeer()
	plain.upgrade()
	plain.write([]byte(query))
	requireClosed(plain)
	for _, playing := range []bool{false, true} {
		owner := makePeer()
		owner.upgrade()
		var observer *peer
		if playing {
			observer = makePeer()
			observer.upgrade()
			writeQuery(observer, reverse, 101)
		}
		writeQuery(owner, playRequest, 200)
		if playing {
			event(observer, "loading")
			step("p")
			event(observer, "playing")
		}
		owner.socket.Close()
		step("w")
		if playing {
			event(observer, "stopped")
			truncated := observer.seal(ack)
			observer.write(truncated[:len(truncated)-1])
			observer.socket.Close()
		}
	}
	step("z")
	raop.Close()
	raop = dial()
	raopWire = bufio.NewReader(raop)
	raopOptions(3)
	raop.Close()
	disconnect := makePeer()
	disconnect.upgrade()
	step("d")
	requireClosed(disconnect)
	must(t, input.Close())
	must(t, command.Wait())
	log := diagnostics.String()
	safariProof := regexp.MustCompile(`(?m)^\[airplay-wire\] method=POST path=/pair-verify protocol=RTSP/1\.0 route=video-pairing status=200 category=pairing conn=(\d+) [^\n]*reason=proof-verified auth=video-verified cseq=absent [^\n]*session_header=1 [^\n]*pair_pd=1$`).FindStringSubmatch(log)
	if safariProof == nil {
		t.Fatal("missing successful Safari-style Pair-Verify diagnostic")
	}
	conn := "conn=" + safariProof[1] + " "
	for _, milestone := range []string{
		conn + "stage=pair-verify result=verified",
		conn + "stage=sap result=complete",
		conn + "stage=fp-setup2 result=envelope-authenticated",
		conn + "stage=upgrade result=encrypted",
		conn + "encrypted_records_rx=1",
		conn + "method=GET path=/playback-info authenticated=1 first=1 route=direct status=200",
		"path=/play authenticated=1 first=0 route=play status=200",
		"reason=proof-rejected", "reason=unsupported-pairing-format", "reason=unsupported-pairing-mode",
		"reason=record-authentication", "reason=encrypted-http-framing",
		"ack=accepted fragmented=1", "ack=rejected reason=body-not-empty",
		"ack=ignored reason=no-event-outstanding", "stage=play-handoff-expired",
		"admitted=6 ", "reverse_upgrades=4", "encrypted_active=0",
		"transport-closed role=play", "stop-class=sender-disconnect", "request=pause",
		"reason=truncated-record", "parser=HPE_INVALID_STATUS",
		"reason=stale-play-connection", "stage=replace-requested", "outstanding=0",
		"stop-class=sender-remove", "action=playlistRemove status=409", "property=isInterestedInDateRange status=200",
		"reservation=transport-reserved", "transition=release-idle",
	} {
		if !strings.Contains(log, milestone) {
			t.Errorf("missing native diagnostic %q", milestone)
		}
	}
	for _, private := range []string{testSession, "different-identity", "secret-native-endpoint", "private-native-query", "private-native-url", "phase3-test-item", "phase3-next-item"} {
		if strings.Contains(log, private) {
			t.Errorf("native diagnostics leaked test input %q", private)
		}
	}
}
