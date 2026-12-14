"""HTTP / WebSocket / Telnet integration. Only the C executable is a server."""
import asyncio
from contextlib import suppress
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import unittest
from urllib.parse import quote, urlencode
from aiohttp import ClientSession, CookieJar, WSMsgType
from test_core import BINARY

ROOT = Path(__file__).resolve().parents[1]
FULL_TRANSCRIPT = []


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def frame(payload, opcode=1, fin=True, masked=True, rsv=0):
    if isinstance(payload, str):
        payload = payload.encode()
    mask = b"test"
    first = (0x80 if fin else 0) | rsv | opcode
    bit = 0x80 if masked else 0
    if len(payload) < 126:
        header = bytes([first, bit | len(payload)])
    elif len(payload) < 65536:
        header = bytes([first, bit | 126]) + struct.pack("!H", len(payload))
    else:
        header = bytes([first, bit | 127]) + struct.pack("!Q", len(payload))
    return header + (mask + bytes(c ^ mask[i % 4] for i, c in enumerate(payload)) if masked else payload)


class FullCIntegration(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.folder = tempfile.TemporaryDirectory(dir=ROOT / "build")
        self.http, self.telnet = free_port(), free_port()
        self.base = f"http://127.0.0.1:{self.http}"
        self.client = ClientSession(cookie_jar=CookieJar(unsafe=True))
        self.websockets, self.streams = [], []
        await self.start_c()

    async def start_c(self):
        self.process = subprocess.Popen([str(BINARY), "--host", "127.0.0.1",
            "--http-port", str(self.http), "--telnet-port", str(self.telnet), "--relay-port", "0",
            "--session-ttl", "2", "--web-root", str(ROOT / "web"),
            "--board", str(Path(self.folder.name) / "board.tsv")], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(60):
            try:
                async with self.client.get(self.base + "/health") as reply:
                    if reply.status == 200:
                        return
            except OSError:
                pass
            await asyncio.sleep(.03)
        self.fail("C HTTP server did not start")

    async def asyncTearDown(self):
        for ws in self.websockets:
            await ws.close()
        for writer in self.streams:
            writer.close()
            with suppress(OSError):
                await writer.wait_closed()
        await self.client.close()
        self.process.terminate()
        self.process.wait(timeout=5)
        self.folder.cleanup()

    async def send(self, ws, command, *args):
        await ws.send_str("\t".join([command, *(quote(str(arg), safe="") for arg in args)]))

    async def until(self, ws, kind):
        async with asyncio.timeout(4):
            async for msg in ws:
                if msg.type == WSMsgType.TEXT:
                    result = json.loads(msg.data)
                    if result["type"] == kind:
                        return result
                else:
                    self.fail(f"WebSocket closed while waiting for {kind}: {msg}")
        self.fail(f"Missing message: {kind}")

    async def ws(self, nickname="modern"):
        ws = await self.client.ws_connect(self.base + "/ws")
        self.websockets.append(ws)
        await self.send(ws, "HELLO", nickname, "web")
        await self.until(ws, "ready")
        await self.until(ws, "posts")
        return ws

    async def login(self, nickname="옛노트북", encoding="cp949"):
        reply = await self.client.post(self.base + "/legacy/login?encoding=" + encoding,
            data=urlencode({"nick": nickname}, encoding=encoding).encode(),
            headers={"Content-Type": "application/x-www-form-urlencoded"})
        return reply, (await reply.read()).decode(encoding)

    async def action(self, action, encoding="cp949", **fields):
        reply = await self.client.get(self.base + "/legacy?view=compose")
        text = (await reply.read()).decode(encoding)
        csrf = re.search(r'name="csrf" value="([a-f0-9]+)"', text).group(1)
        return await self.client.post(self.base + "/legacy/action",
            data=urlencode({"csrf": csrf, "action": action, **fields}, encoding=encoding).encode(),
            headers={"Content-Type": "application/x-www-form-urlencoded"})

    async def tcp(self, telnet=False):
        reader, writer = await asyncio.open_connection("127.0.0.1", self.telnet if telnet else self.http)
        self.streams.append(writer)
        return reader, writer

    async def raw_ws(self, extra=b""):
        reader, writer = await self.tcp()
        request = (f"GET /ws HTTP/1.1\r\nHost: 127.0.0.1:{self.http}\r\nUpgrade: websocket\r\n"
                   "Connection: keep-alive, Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n").encode()
        writer.write(request + extra)
        await writer.drain()
        headers = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), 4)
        self.assertIn(b"101 Switching Protocols", headers)
        self.assertIn(b"s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", headers)
        return reader, writer

    async def read_frame(self, reader):
        async with asyncio.timeout(4):
            first, second = await reader.readexactly(2)
            length = second & 127
            if length == 126:
                length = struct.unpack("!H", await reader.readexactly(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", await reader.readexactly(8))[0]
            self.assertFalse(second & 128)
            return first & 15, await reader.readexactly(length)

    async def test_01_static_http_and_health(self):
        """C가 HTML CSS JS와 상태 응답을 직접 제공"""
        for path, content in [("/", "RETRO LINK"), ("/static/app.js", "WebSocket"), ("/static/style.css", ":root")]:
            async with self.client.get(self.base + path) as reply:
                self.assertEqual(reply.status, 200)
                self.assertIn(content, await reply.text())
        async with self.client.get(self.base + "/health") as reply:
            self.assertEqual((await reply.json())["server"], "C")

    async def test_02_http10_cp949_cookie_session(self):
        """HTTP1.0 CP949 폼과 HTTP 종료 후 쿠키 세션 유지"""
        reader, writer = await self.tcp()
        body = urlencode({"nick": "구형웹"}, encoding="cp949").encode()
        writer.write((f"POST /legacy/login?encoding=cp949 HTTP/1.0\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: {len(body)}\r\n\r\n").encode() + body)
        await writer.drain()
        response = await asyncio.wait_for(reader.read(), 4)
        self.assertTrue(response.startswith(b"HTTP/1.0 302"))
        token = re.search(br"retro_sid=([a-f0-9]+)", response).group(1)
        for _ in range(2):
            r, w = await self.tcp()
            w.write(b"GET /legacy HTTP/1.0\r\nCookie: retro_sid=" + token + b"\r\n\r\n")
            await w.drain()
            response = await asyncio.wait_for(r.read(), 4)
            self.assertIn("구형웹".encode("cp949"), response)
            self.assertNotIn(b"Transfer-Encoding", response)

    async def test_03_legacy_and_modern_chat(self):
        """IE5 방식 HTTP와 최신 WebSocket의 한글 양방향 대화"""
        ws = await self.ws()
        reply, text = await self.login()
        self.assertEqual(reply.status, 200)
        self.assertIn("옛노트북", text)
        await self.action("say", text="IE5 폼의 한글 인사")
        self.assertEqual((await self.until(ws, "chat"))["text"], "IE5 폼의 한글 인사")
        await self.send(ws, "SAY", "현대 웹의 답장")
        await self.until(ws, "ok")
        async with self.client.get(self.base + "/legacy") as reply:
            self.assertIn("현대 웹의 답장", (await reply.read()).decode("cp949"))
        await self.send(ws, "WHO")
        users = (await self.until(ws, "users"))["users"]
        self.assertIn("ie5", [u["source"] for u in users])

    async def test_04_telnet_and_modern_chat(self):
        """DOS 방식 Telnet과 최신 웹의 한글 양방향 전달"""
        ws = await self.ws()
        reader, writer = await self.tcp(telnet=True)
        await reader.readuntil(b"Nickname > ")
        writer.write("도스\r\n1\r\nDOS에서 보낸 인사\r\n".encode("cp949"))
        await writer.drain()
        self.assertEqual((await self.until(ws, "chat"))["text"], "DOS에서 보낸 인사")
        await self.send(ws, "SAY", "웹에서 DOS로")
        result = await asyncio.wait_for(reader.readuntil("웹에서 DOS로".encode("cp949")), 4)
        self.assertIn("DOS에서 보낸 인사".encode("cp949"), result)

    async def test_05_board_between_all_three_paths(self):
        """HTTP WebSocket Telnet의 공통 파일 게시판 작성과 조회"""
        ws = await self.ws()
        await self.login()
        response = await self.action("post", title="IE5 기록", body="한글 본문 <script>")
        self.assertIn("&lt;script&gt;", (await response.read()).decode("cp949"))
        await self.send(ws, "READ", 1)
        self.assertEqual((await self.until(ws, "post"))["title"], "IE5 기록")
        await self.send(ws, "POST", "웹 기록", "WebSocket 본문")
        await self.until(ws, "saved")
        reader, writer = await self.tcp(telnet=True)
        await reader.readuntil(b"Nickname > ")
        writer.write(b"dos-board\r\n/read 2\r\n/post DOS title|DOS body\r\n")
        await writer.drain()
        self.assertIn(b"WebSocket", await asyncio.wait_for(reader.readuntil(b"Saved"), 4))
        async with self.client.get(self.base + "/legacy?view=read&id=3") as reply:
            self.assertIn("DOS body", (await reply.read()).decode("cp949"))

    async def test_06_charset_selection_and_entities(self):
        """CP949 EUCKR UTF8 폼 및 표현 불가 문자의 HTML 엔티티"""
        ws = await self.ws()
        for index, encoding in enumerate(("cp949", "euc-kr", "utf-8")):
            response, text = await self.login("한글" + str(index), encoding)
            self.assertEqual(response.status, 200)
            self.assertIn("한글", text)
        await self.login("cp949-reader", "cp949")
        await self.send(ws, "SAY", "emoji 🙂")
        await self.until(ws, "ok")
        async with self.client.get(self.base + "/legacy") as reply:
            self.assertIn("&#128578;", (await reply.read()).decode("cp949"))

    async def test_07_refresh_and_xss(self):
        """입력 화면 자동 갱신 방지와 HTML 이스케이프"""
        ws = await self.ws()
        await self.login()
        await self.send(ws, "SAY", '<script>alert("x")</script> & test')
        await self.until(ws, "ok")
        async with self.client.get(self.base + "/legacy") as reply:
            text = (await reply.read()).decode("cp949")
            self.assertIn('http-equiv="refresh"', text)
            self.assertIn("&lt;script&gt;", text)
            self.assertNotIn("<script>", text)
        for view in ("compose", "write"):
            async with self.client.get(self.base + "/legacy?view=" + view) as reply:
                self.assertNotIn('http-equiv="refresh"', (await reply.read()).decode("cp949"))

    async def test_08_csrf_and_origin(self):
        """폼 CSRF 검사와 다른 Origin 접속 거부"""
        await self.login()
        reply = await self.client.post(self.base + "/legacy/action", data={"action": "quit", "csrf": "wrong"})
        self.assertEqual(reply.status, 403)
        for path in ("/ws", "/legacy"):
            reply = await self.client.get(self.base + path, headers={"Origin": "http://other.example"})
            self.assertEqual(reply.status, 403)

    async def test_09_logout_and_expiry_are_isolated(self):
        """HTTP 세션 종료와 만료 후 다른 웹 연결 유지"""
        ws = await self.ws()
        await self.login()
        await self.action("quit")
        await self.login("expire-me")
        await asyncio.sleep(3)
        async with self.client.get(self.base + "/health") as reply:
            self.assertEqual((await reply.json())["legacy_sessions"], 0)
        await self.send(ws, "SAY", "still connected")
        self.assertEqual((await self.until(ws, "chat"))["text"], "still connected")

    async def test_10_rfc_handshake_and_coalesced_first_frame(self):
        """RFC 연결 협상과 HTTP 업그레이드 뒤 즉시 도착한 프레임"""
        reader, writer = await self.raw_ws(frame("HELLO\tcoalesced\tweb"))
        opcode, payload = await self.read_frame(reader)
        self.assertEqual(opcode, 1)
        self.assertEqual(json.loads(payload)["type"], "ready")

    async def test_11_fragments_and_ping(self):
        """WebSocket 분할 메시지 사이 Ping과 Pong 처리"""
        reader, writer = await self.raw_ws()
        writer.write(frame("HELLO\tfrag", fin=False) + frame("probe", opcode=9) + frame("mented\tweb", opcode=0))
        await writer.drain()
        opcode, payload = await self.read_frame(reader)
        self.assertEqual((opcode, payload), (10, b"probe"))
        opcode, payload = await self.read_frame(reader)
        self.assertEqual(json.loads(payload)["nick"], "fragmented")

    async def test_12_invalid_websocket_frames(self):
        """마스킹 RSV 제어 프레임 및 UTF8 규약 위반 처리"""
        examples = [(frame("x", masked=False), 1002), (frame("x", rsv=64), 1002),
            (frame("x", opcode=9, fin=False), 1002), (frame(b"\xff"), 1007),
            (frame("x", opcode=2), 1003), (frame("x" * 8192), 1009),
            (frame(b"x", opcode=8), 1002)]
        for packet, code in examples:
            reader, writer = await self.raw_ws()
            writer.write(packet)
            await writer.drain()
            opcode, payload = await self.read_frame(reader)
            self.assertEqual(opcode, 8)
            self.assertEqual(struct.unpack("!H", payload[:2])[0], code)

    async def test_13_http_framing_and_paths(self):
        """HTTP 길이와 전송 방식 검사 및 허용 경로 제한"""
        cases = [(b"POST /legacy/login HTTP/1.0\r\n\r\n", 411),
            (b"POST /legacy/login HTTP/1.0\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx", 400),
            (b"POST /legacy/login HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n", 501),
            (b"POST /legacy/login HTTP/1.0\r\nContent-Length: 8193\r\n\r\n", 413),
            (b"GET /../../server/server.c HTTP/1.0\r\n\r\n", 404)]
        for packet, status in cases:
            reader, writer = await self.tcp()
            writer.write(packet)
            await writer.drain()
            self.assertTrue((await asyncio.wait_for(reader.read(), 4)).startswith(f"HTTP/1.0 {status}".encode()))
        async with self.client.head(self.base + "/static/app.js") as reply:
            self.assertEqual(reply.status, 200)
            self.assertEqual(await reply.read(), b"")
        reader, writer = await self.tcp()
        writer.write(b"HEAD /legacy HTTP/1.0\r\n\r\n")
        await writer.drain()
        response = await asyncio.wait_for(reader.read(), 4)
        self.assertEqual(response.split(b"\r\n\r\n", 1)[1], b"")

    async def test_14_real_event_observation(self):
        """C의 실제 recv send 저장 종료 이벤트가 관찰 WebSocket에 전달"""
        observer = await self.client.ws_connect(self.base + "/events")
        self.websockets.append(observer)
        await self.until(observer, "events")
        ws = await self.ws()
        await self.send(ws, "POST", "event test", "stored")
        await self.until(ws, "saved")
        await ws.close()
        found = set()
        async with asyncio.timeout(4):
            while not {"receive", "send", "store", "close"} <= found:
                event = await observer.receive_json()
                if event.get("source") == "web":
                    found.add(event["kind"])
                    self.assertGreater(event["time"], 0)
                    self.assertNotEqual(event["source"], "observer")

    async def test_15_file_persistence(self):
        """C 단일 서버 재시작 후 웹 게시판 복원"""
        ws = await self.ws()
        await self.send(ws, "POST", "재시작 제목", "C 파일 저장 본문")
        await self.until(ws, "saved")
        await ws.close()
        self.process.terminate()
        self.process.wait(timeout=5)
        await self.start_c()
        other = await self.ws("after")
        await self.send(other, "READ", 1)
        self.assertEqual((await self.until(other, "post"))["body"], "C 파일 저장 본문")

    async def test_16_fragmented_http_request(self):
        """분할 도착한 HTTP 헤더와 폼 본문 조립"""
        reader, writer = await self.tcp()
        packet = b"POST /legacy/login HTTP/1.0\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 10\r\n\r\nnick=split"
        for fragment in (packet[:20], packet[20:-4], packet[-4:]):
            writer.write(fragment)
            await writer.drain()
            await asyncio.sleep(.01)
        self.assertIn(b"302 Found", await asyncio.wait_for(reader.read(), 4))

    async def test_17_websocket_limits_and_recovery(self):
        """웹 명령 입력 제한 뒤 정상 명령 처리 유지"""
        ws = await self.ws()
        await self.send(ws, "SAY", "x" * 901)
        self.assertIn("900", (await self.until(ws, "error"))["message"])
        await self.send(ws, "POST", "", "body")
        await self.until(ws, "error")
        await self.send(ws, "SAY", "valid after errors")
        self.assertEqual((await self.until(ws, "chat"))["text"], "valid after errors")

    async def test_18_capture_three_path_demo(self):
        """보고서용 C 직접 접속과 세 경로 공통 서비스 증빙 수집"""
        global FULL_TRANSCRIPT
        ws = await self.ws("modern-demo")
        await self.login("IE5-demo")
        await self.action("say", text="IE5 HTTP 폼에서 C 서버로")
        chat = await self.until(ws, "chat")
        reader, writer = await self.tcp(telnet=True)
        await reader.readuntil(b"Nickname > ")
        writer.write("DOS-demo\r\n/post 세 경로 공유|Telnet에서 저장하고 웹에서 읽습니다\r\n".encode("cp949"))
        await writer.drain()
        await asyncio.wait_for(reader.readuntil(b"Saved"), 4)
        await self.send(ws, "READ", 1)
        post = await self.until(ws, "post")
        await self.send(ws, "WHO")
        users = await self.until(ws, "users")
        FULL_TRANSCRIPT = [{"title": "IE5 HTTP to modern WebSocket", "data": chat},
                           {"title": "Telnet post read through WebSocket", "data": post},
                           {"title": "Three paths in one C service", "data": users}]
        self.assertEqual({u["source"] for u in users["users"]}, {"web", "ie5", "telnet"})

    async def test_19_failed_legacy_post_keeps_escaped_draft(self):
        """구형 폼 저장 오류 시 제목·본문 유지와 안전한 수정 후 저장"""
        await self.login()
        title = "가" * 61 + '"<x>'
        body = '</textarea><script>alert("draft")</script>'
        reply = await self.action("post", title=title, body=body)
        page = (await reply.read()).decode("cp949")
        self.assertEqual(reply.status, 400)
        self.assertIn("게시글 작성", page)
        self.assertIn("가" * 61 + "&quot;&lt;x&gt;", page)
        self.assertIn("&lt;/textarea&gt;&lt;script&gt;", page)
        self.assertNotIn("<script>", page)
        self.assertNotIn('http-equiv="refresh"', page)
        reply = await self.action("post", title="수정한 제목", body="수정한 본문")
        self.assertEqual(reply.status, 200)
        self.assertIn("수정한 본문", (await reply.read()).decode("cp949"))

    async def test_20_failed_legacy_message_keeps_text(self):
        """구형 폼의 길이 초과 메시지를 지우지 않고 수정 기회 제공"""
        await self.login()
        reply = await self.action("say", text="x" * 901)
        page = (await reply.read()).decode("cp949")
        self.assertEqual(reply.status, 400)
        self.assertIn('value="' + "x" * 901 + '"', page)
        self.assertNotIn('http-equiv="refresh"', page)
        reply = await self.action("say", text="수정 후 전송")
        self.assertEqual(reply.status, 200)
        self.assertIn("수정 후 전송", (await reply.read()).decode("cp949"))

    async def test_21_twenty_simultaneous_users(self):
        """20명 동시 대화·게시글 번호와 일부 종료 후 남은 연결 유지"""
        peers = await asyncio.gather(*(self.ws("user-" + str(i)) for i in range(20)))
        await asyncio.gather(*(self.send(ws, "SAY", "message-" + str(i)) for i, ws in enumerate(peers)))

        async def receive_all(ws):
            names = set()
            async with asyncio.timeout(8):
                while len(names) < 20:
                    names.add((await self.until(ws, "chat"))["nick"])
            self.assertEqual(names, {"user-" + str(i) for i in range(20)})

        await asyncio.gather(*(receive_all(ws) for ws in peers))
        await asyncio.gather(*(self.send(ws, "POST", "concurrent-" + str(i), "body") for i, ws in enumerate(peers[-5:])))
        saved = await asyncio.gather(*(self.until(ws, "saved") for ws in peers[-5:]))
        self.assertEqual({p["id"] for p in saved}, {1, 2, 3, 4, 5})
        await asyncio.gather(*(ws.close() for ws in peers[:10]))
        await self.send(peers[-1], "WHO")
        async with asyncio.timeout(4):
            while True:
                users = await self.until(peers[-1], "users")
                if len(users["users"]) == 10:
                    break
        self.assertEqual({u["nick"] for u in users["users"]}, {"user-" + str(i) for i in range(10, 20)})

    async def test_22_saved_post_survives_process_kill(self):
        """저장 완료 응답 뒤 강제 종료해도 게시글 복원"""
        ws = await self.ws()
        await self.send(ws, "POST", "강제 종료 전 기록", "저장 완료된 본문")
        await self.until(ws, "saved")
        self.process.kill()
        self.process.wait(timeout=5)
        await ws.close()
        await self.start_c()
        other = await self.ws("after-kill")
        await self.send(other, "READ", 1)
        self.assertEqual((await self.until(other, "post"))["body"], "저장 완료된 본문")

    async def test_23_failed_logins_do_not_exhaust_sessions(self):
        """중복 닉네임 접속 70회 거부 후에도 새 HTTP 세션 생성"""
        await self.ws("occupied")
        for _ in range(70):
            reply, page = await self.login("occupied")
            self.assertEqual(reply.status, 400)
            self.assertIn("Nickname already in use", page)
        reply, page = await self.login("retry-success")
        self.assertEqual(reply.status, 200)
        self.assertIn("retry-success", page)
        async with self.client.get(self.base + "/health") as reply:
            self.assertEqual((await reply.json())["legacy_sessions"], 1)

    async def test_24_startup_reports_missing_web_assets(self):
        """웹 폴더 누락 시 데이터 생성 전에 명확한 시작 오류"""
        board = Path(self.folder.name) / "not-created.tsv"
        result = subprocess.run([str(BINARY), "--http-port", str(free_port()),
            "--telnet-port", str(free_port()), "--web-root", str(Path(self.folder.name) / "missing-web"),
            "--board", str(board)], capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"Cannot read web asset", result.stderr)
        self.assertFalse(board.exists())

    @unittest.skipUnless(os.name == "posix", "POSIX descriptor bounds")
    async def test_25_high_listener_descriptor_is_rejected(self):
        """select 범위를 넘는 상속 FD 환경에서 안전하게 시작 실패"""
        wrapper = ("import os,sys; "
            "fds=[os.open('/dev/null',os.O_RDONLY) for _ in range(1100)]; "
            "[os.set_inheritable(fd,True) for fd in fds]; "
            "os.execv(sys.argv[1],sys.argv[1:])")
        result = subprocess.run([sys.executable, "-c", wrapper, str(BINARY.resolve()),
            "--http-port", "0", "--telnet-port", str(free_port()),
            "--board", str(Path(self.folder.name) / "high-fd.tsv")], capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"Cannot bind TCP listeners", result.stderr)

    async def test_26_corrupt_board_is_not_overwritten(self):
        """손상된 게시판 파일은 시작을 거부하고 원본 보존"""
        board = Path(self.folder.name) / "corrupt.tsv"
        content = b"1\t123\tauthor\ttitle\tbody without final newline"
        board.write_bytes(content)
        result = subprocess.run([str(BINARY), "--http-port", "0", "--telnet-port", str(free_port()),
            "--board", str(board)], capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"Cannot read/create board file", result.stderr)
        self.assertEqual(board.read_bytes(), content)


if __name__ == "__main__":
    unittest.main()
