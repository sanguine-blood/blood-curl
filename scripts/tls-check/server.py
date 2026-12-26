"""usage: server.py DIR

Servers for tls-test.sh, on free ports of 127.0.0.1 and with the certificates in DIR. Writes a line with name and port for each to DIR/ports, then the line "ready". Ends by itself after five minutes."""
import collections
import contextlib
import itertools
import select
import socket
import ssl
import struct
import sys
import threading

DIR = sys.argv[1]
LIMIT = 15  # seconds that any one step may take
V = ssl.TLSVersion


def context(cert, oldest=V.TLSv1_2, newest=V.TLSv1_3, clients=ssl.CERT_NONE, protocols=("http/1.1",)):
    c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    c.load_cert_chain(f"{DIR}/{cert}.pem", f"{DIR}/{cert}.key")
    if newest < V.TLSv1_2:
        c.set_ciphers("ALL:@SECLEVEL=0")
    c.minimum_version, c.maximum_version = oldest, newest
    c.set_alpn_protocols(protocols)
    if clients != ssl.CERT_NONE:
        c.verify_mode = clients
        c.load_verify_locations(f"{DIR}/trusted.pem")
    return c


def client_name(conn):
    cert = conn.getpeercert() or {"subject": [[("commonName", "nobody")]]}
    return dict(pair for part in cert["subject"] for pair in part)["commonName"]


def report(conn, number, request):
    """What the client's test looks at: how it got here."""
    return f"{conn.version()} {conn.selected_alpn_protocol()} connection {number} request {request} from {client_name(conn)}".encode()


def web(conn, number):
    (http2 if conn.selected_alpn_protocol() == "h2" else http1)(conn, number)


def next_request(stream):
    """The target and the body of the next request, or None if there is none."""
    if not (first := stream.readline()):
        return None
    length = 0
    while (line := stream.readline()) not in (b"\r\n", b""):
        name, value = line.split(b":", 1)
        if name.lower() == b"content-length":
            length = int(value)
    return first.split()[1], stream.read(length)


arrived = collections.Counter()  # how often each body has come in whole, by its first line
gone = threading.Semaphore(0)  # goes up when a connection has been closed because a request asked for it
gathering = {n: threading.Barrier(n, timeout=5) for n in (2, 8)}


def note(body):
    """Counts `body`, unless it asks for a count. The body of the answer."""
    if body.startswith(b"count "):
        return b"%d" % arrived[body[6:]]
    arrived[body.split(b"\n")[0]] += 1
    return body


def give_up(conn):
    """Says that nothing more comes and then resets the connection. The next write to it raises SIGPIPE, where a reset alone would be an error at first."""
    raw = socket.socket(fileno=conn.detach())
    raw.shutdown(socket.SHUT_WR)
    raw.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    raw.close()
    gone.release()


def leave(conn, body):
    """Ends a connection without a word about the last request, in the way that its body names second."""
    way = body.split()[1]
    if way == b"politely":
        say_goodbye(conn)
    if way == b"hard":
        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        conn.close()
    else:
        hang_up(conn)


PART = 5000  # what narrow.c lets through of a request


def cut(conn, body):
    """Leaves in the way that `body` names second once a part of another request is there. Without TLS it leaves soon, since narrow.c waits for that before it lets anything through."""
    if isinstance(conn, ssl.SSLSocket):
        for _ in range(3000):
            if len(socket.socket.recv(conn, PART, socket.MSG_PEEK)) == PART:
                break
            threading.Event().wait(0.005)
    else:
        threading.Event().wait(0.1)
    leave(conn, body)


def http1(conn, number):
    stream = conn.makefile("rb")
    for request in itertools.count(1):
        if (asked := next_request(stream)) is None:
            return
        target, body = asked
        body = note(body) or report(conn, number, request) + b" for " + target
        if request > 1 and body.startswith(b"leave "):
            return leave(conn, body)
        if body == b"later":
            threading.Event().wait(0.1)
        if body == b"after that":
            gone.acquire(timeout=LIMIT)
            threading.Event().wait(0.02)
        if body.startswith(b"gather "):
            # Nobody gets an answer until this many have asked, each on a connection of its own.
            try:
                gathering[int(body.split()[1])].wait()
            except threading.BrokenBarrierError:
                return
            conn.sendall(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: %d\r\n\r\n%s" % (len(body), body))
            return
        conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n%s" % (len(body), body))
        if body == b"then give up":
            return give_up(conn)
        if body.startswith(b"cut "):
            return cut(conn, body)


def raw(conn, _):
    """Sends the body of a request back as the whole answer, head and all. Does for a proxy as well. The connection ends without a word of TLS, unless the body asks for it."""
    if asked := next_request(conn.makefile("rb")):
        conn.sendall(note(asked[1]))
        if asked[1].endswith(b"politely"):
            say_goodbye(conn)
    hang_up(conn)


class Boxed:
    """A server's side of TLS that sends nothing before `flush`, so that the client gets all of it in one go."""

    def __init__(self, conn, tls):
        self.conn, self.came, self.leaving = conn, ssl.MemoryBIO(), ssl.MemoryBIO()
        inside = tls.wrap_bio(self.came, self.leaving, server_side=True)
        self.write = inside.write
        self.read = lambda: self.step(inside.read)
        self.step(inside.do_handshake)

    def step(self, act):
        while True:
            try:
                return act()
            except ssl.SSLWantReadError:
                self.flush()
                self.came.write(self.conn.recv(65536))

    def flush(self):
        self.conn.sendall(self.leaving.read())


def ticketed(n):
    """Answers a request after `n` tickets for later connections."""
    tls = context("good", oldest=V.TLSv1_3)
    tls.num_tickets = n

    def talk(conn, _):
        box = Boxed(conn, tls)
        box.read()
        box.write(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi")
        box.flush()
        hang_up(conn)

    return talk


DATA, HEADERS, RST_STREAM, SETTINGS, PING, GOAWAY, WINDOW_UPDATE = 0, 1, 3, 4, 6, 7, 8
END_STREAM = ACK = 1
END_HEADERS = 4
OK = b"\x88"  # `:status: 200`
CONNECTION = b"connection", b"!\xea\xa8\xa4I\x8fW"  # the name of a header, as it is and in the Huffman code


def frame(kind, flags, on, data=b""):
    return struct.pack(">I", len(data))[1:] + bytes([kind, flags]) + struct.pack(">I", on) + data


CRUMBS = 100, 3000  # how many requests it takes, and the length of each answer


def crumbs(conn, _):
    """Answers many requests at once, as a server would that sends each byte on its own as soon as it has it."""
    box, asked, data = Boxed(conn, context("good", protocols=("h2",))), [], b""
    box.write(frame(SETTINGS, 0, 0))
    while len(asked) < CRUMBS[0]:
        data += box.read()
        at = 24  # after the client's preface
        while len(data) >= at + 9 and len(data) >= (end := at + 9 + int.from_bytes(data[at : at + 3], "big")):
            if data[at + 3] == HEADERS:
                asked.append(int.from_bytes(data[at + 5 : at + 9], "big"))
            at = end
        asked = sorted(set(asked))
    box.write(frame(SETTINGS, ACK, 0))
    for on in asked:
        box.write(frame(HEADERS, END_HEADERS, on, OK))
    crumb = [frame(DATA, 0, on, b"x") for on in asked]
    for _ in range(CRUMBS[1]):
        for each in crumb:
            box.write(each)
    for on in asked:
        box.write(frame(DATA, END_STREAM, on))
    box.flush()
    # An older libcurl can lose the end of the answers if the connection ends without a goodbye.
    while conn.recv(65536):
        pass


def http2(conn, number):
    """Answers a request as its body asks for. An empty one gets the report, and any that this does not know is sent back."""
    stream = conn.makefile("rb")
    room, first_room = 65535, 65535  # what the client still takes, on all streams together and on a new one
    rooms, bodies, waiting, gathered = {}, {}, {}, []
    last = 2**31  # the last request to take
    asked_for = None  # what to tell once the connection is closed

    def send(*what):
        conn.sendall(frame(*what))

    def answer(on, body):
        if body.startswith(b"gather "):
            # Nobody gets an answer until this many have asked, which only happens if they share the connection.
            gathered.append((on, body))
            if len(gathered) == int(body.split()[1]):
                for each, words in gathered:
                    send(HEADERS, END_HEADERS, each, OK)
                    waiting[each] = words
        elif body == b"never":
            pass
        elif body == b"last call":
            # Every request after this one is told to go elsewhere, those that are here already as well.
            nonlocal last
            last = on
            send(GOAWAY, 0, 0, struct.pack(">II", on, 0))
            send(HEADERS, END_HEADERS, on, OK)
            waiting[on] = body
        elif body.startswith(b"then "):
            # Closes the connection at once, with or without a word.
            nonlocal asked_for
            asked_for = gone
            send(HEADERS, END_HEADERS, on, OK)
            send(DATA, END_STREAM, on, body)
            if body == b"then say goodbye":
                send(GOAWAY, 0, 0, struct.pack(">II", on, 0))
            return False
        elif body.startswith(b"refuse ") and on > 1:
            send(RST_STREAM, 0, on, struct.pack(">I", 7))
        elif body.startswith(b"exclude ") and on > 1:
            # It crossed with the goodbye of a server that took the one before it for the last.
            send(GOAWAY, 0, 0, struct.pack(">II", on - 2, 0))
            return False
        elif body.startswith(b"downgrade "):
            send(RST_STREAM, 0, on, struct.pack(">I", 13))
        elif body == b"break off":
            # In one go, so that whoever has read the body can know of the end.
            conn.sendall(frame(HEADERS, END_HEADERS, on, OK) + frame(DATA, 0, on, b"some") + frame(RST_STREAM, 0, on, struct.pack(">I", 2)))
        elif body == b"trailer":
            send(HEADERS, END_HEADERS, on, OK)
            send(DATA, 0, on, b"body")
            send(HEADERS, END_HEADERS | END_STREAM, on, b"\x00\x05x-end\x011")
        else:
            send(HEADERS, END_HEADERS, on, OK)
            waiting[on] = body or report(conn, number, (on + 1) // 2)
        return True

    stream.read(24)  # the client's preface
    send(SETTINGS, 0, 0)
    while head := stream.read(9):
        length, kind, flags, on = struct.unpack(">I", b"\0" + head[:3])[0], head[3], head[4], struct.unpack(">I", head[5:])[0]
        data = stream.read(length)
        if on > last:
            continue
        if kind == HEADERS:
            rooms[on], bodies[on] = first_room, b"sent a Connection header" if any(name in data for name in CONNECTION) else b""
        elif kind == DATA and length:
            bodies[on] += data
            send(WINDOW_UPDATE, 0, 0, struct.pack(">I", length))
            send(WINDOW_UPDATE, 0, on, struct.pack(">I", length))
        elif kind == SETTINGS and not flags & ACK:
            for i in range(0, length, 6):
                name, value = struct.unpack(">HI", data[i : i + 6])
                if name == 4:  # INITIAL_WINDOW_SIZE, which changes the open streams as well
                    rooms = {s: n + value - first_room for s, n in rooms.items()}
                    first_room = value
            send(SETTINGS, ACK, 0)
        elif kind == PING and not flags & ACK:
            send(PING, ACK, 0, data)
        elif kind == WINDOW_UPDATE:
            more = struct.unpack(">I", data)[0]
            if on == 0:
                room += more
            elif on in rooms:
                rooms[on] += more
        elif kind == RST_STREAM:
            waiting.pop(on, None)
        if kind in (HEADERS, DATA) and flags & END_STREAM:
            body = note(bodies.pop(on))
            if body.startswith(b"leave ") and on > 1:
                return leave(conn, body)
            if body.startswith(b"cut "):
                send(HEADERS, END_HEADERS, on, OK)
                send(DATA, END_STREAM, on, body)
                return cut(conn, body)
            if not answer(on, body):
                break
        for each in list(waiting):
            while each in waiting and (n := min(room, rooms[each], 16384, len(waiting[each]))) > 0:
                part, waiting[each] = waiting[each][:n], waiting[each][n:]
                room, rooms[each] = room - n, rooms[each] - n
                send(DATA, 0 if waiting[each] else END_STREAM, each, part)
                if not waiting[each]:
                    del waiting[each]
    say_goodbye(conn)  # libcurl 7.80 takes back a finished answer if the connection ends without one
    hang_up(conn, asked_for)


drops = itertools.count()


def drop(conn, _):
    """Hangs up in the middle of a large request, in turn with the rest unread, at once, and after the client has filled every buffer."""
    way = next(drops) % 3
    conn.recv(1000)
    if way == 1:
        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    if way == 2:
        threading.Event().wait(0.05)


def socks5_deny(conn, _):
    """Requests SOCKS5 username/password auth so libcurl formats the secret credentials, then rejects them."""
    if conn.recv(64):
        conn.sendall(b"\x05\x02")
        if conn.recv(512):
            conn.sendall(b"\x01\x01")


def tunnel(conn, _):
    """A proxy for CONNECT. Every name leads back to this machine. Nobody who shows a certificate is let through, because clients should not show theirs to a proxy. The status is one that a client would not mistake for the server's own."""
    head = b""
    while not head.endswith(b"\r\n\r\n"):
        if not (byte := conn.recv(1)):
            return
        head += byte
    if isinstance(conn, ssl.SSLSocket) and client_name(conn) != "nobody":
        conn.sendall(b"HTTP/1.1 403 Not you\r\nContent-Length: 0\r\n\r\n")
        return
    there = socket.create_connection(("127.0.0.1", int(head.split()[1].rsplit(b":", 1)[1])), LIMIT)
    conn.sendall(b"HTTP/1.1 299 Connected\r\n\r\n")
    ends = {conn: there, there: conn}
    while ready := ([conn] if isinstance(conn, ssl.SSLSocket) and conn.pending() else select.select(list(ends), [], [], LIMIT)[0]):
        for end in ready:
            data = end.recv(65536)
            if not data:
                there.close()
                return
            ends[end].sendall(data)


def say_goodbye(conn):
    """The one that TLS has. Does not wait for the client's, just as real servers do not."""
    conn.settimeout(0)
    with contextlib.suppress(OSError):
        conn.unwrap()


def hang_up(conn, told=None):
    """Closes after the client has, and releases `told` when the client can know of it. Closing with something still unread would take back what is on its way to the client."""
    raw = socket.socket(fileno=conn.detach())
    try:
        raw.settimeout(LIMIT)
        raw.shutdown(socket.SHUT_WR)
        if told:
            told.release()
        while raw.recv(65536):
            pass
    except OSError:
        pass
    raw.close()


def serve(name, tls, talk):
    listener = socket.create_server(("127.0.0.1", 0), backlog=64)

    def one(plain, number):
        plain.settimeout(LIMIT)
        conn = tls.wrap_socket(plain, server_side=True, do_handshake_on_connect=False) if tls else plain
        try:
            if tls:
                conn.do_handshake()
            talk(conn, number)
        except OSError as e:
            print(f"{name} connection {number}: {e}", flush=True)
            if isinstance(e, ssl.SSLError):
                hang_up(conn)
        conn.close()

    def accept():
        for number in itertools.count(1):
            threading.Thread(target=one, args=(listener.accept()[0], number), daemon=True).start()

    threading.Thread(target=accept, daemon=True).start()
    return f"{name} {listener.getsockname()[1]}\n"


def speaks_1_1(port):
    """Whether TLS 1.1 works at all here, since some systems build OpenSSL without it."""
    c = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    c.check_hostname, c.verify_mode = False, ssl.CERT_NONE
    c.set_ciphers("ALL:@SECLEVEL=0")
    c.minimum_version = c.maximum_version = V.TLSv1_1
    try:
        with c.wrap_socket(socket.create_connection(("127.0.0.1", port), LIMIT)) as conn:
            return conn.version() == "TLSv1.1"
    except OSError:
        return False


both = ("h2", "http/1.1")
lines = [
    serve("any", context("good"), web),
    serve("only-1.2", context("good", newest=V.TLSv1_2), web),
    serve("only-1.3", context("good", oldest=V.TLSv1_3), web),
    serve("expired", context("expired"), web),
    serve("not-yet", context("not-yet"), web),
    serve("elsewhere", context("elsewhere"), web),
    serve("stranger", context("stranger"), web),
    serve("self-signed", context("self-signed"), web),
    serve("odd", context("odd"), web),
    serve("mutual-1.2", context("good", newest=V.TLSv1_2, clients=ssl.CERT_REQUIRED), web),
    serve("mutual-1.3", context("good", oldest=V.TLSv1_3, clients=ssl.CERT_REQUIRED), web),
    serve("http2", context("good", protocols=both), web),
    serve("plain", None, http1),
    serve("raw", None, raw),
    serve("raw-1.2", context("good", newest=V.TLSv1_2), raw),
    serve("raw-1.3", context("good", oldest=V.TLSv1_3), raw),
    serve("few-tickets", None, ticketed(50)),
    serve("many-tickets", None, ticketed(5000)),
    serve("crumbs", None, crumbs),
    serve("drop", None, drop),
    serve("drop-1.2", context("good", newest=V.TLSv1_2), drop),
    serve("drop-1.3", context("good", oldest=V.TLSv1_3), drop),
    serve("proxy", None, tunnel),
    serve("socks5-deny", None, socks5_deny),
    serve("tls-proxy", context("good", clients=ssl.CERT_OPTIONAL), tunnel),
    serve("tls-proxy-1.2", context("good", newest=V.TLSv1_2), tunnel),
    serve("tls-proxy-elsewhere", context("elsewhere"), tunnel),
    serve("tls-proxy-stranger", context("stranger"), tunnel),
]
old = serve("only-1.1", context("good", oldest=V.TLSv1_1, newest=V.TLSv1_1), web)
if speaks_1_1(int(old.split()[1])):
    lines.append(old)
with open(f"{DIR}/ports", "w") as f:
    f.writelines(lines + ["ready\n"])
threading.Event().wait(300)
