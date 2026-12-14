"""Stages 1/2: a real C process and Telnet sockets, Python standard library only."""
import asyncio
from contextlib import suppress
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("RETRO_SERVER", str(ROOT / "build" / ("retro-server.exe" if os.name == "nt" else "retro-server"))))
DEMO_TRANSCRIPT = []


class Terminal:
    def __init__(self, reader, writer, encoding):
        self.reader, self.writer, self.encoding = reader, writer, encoding

    async def expect(self, marker="> "):
        return await asyncio.wait_for(self.reader.readuntil(marker.encode(self.encoding)), 4)

    async def send(self, text):
        self.writer.write((text + "\r\n").encode(self.encoding))
        await self.writer.drain()

    async def close(self):
        self.writer.close()
        with suppress(OSError):
            await self.writer.wait_closed()


class CoreTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.folder = tempfile.TemporaryDirectory(dir=ROOT / "build")
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            self.port = listener.getsockname()[1]
        self.terminals = []
        await self.start_server()

    async def start_server(self):
        self.process = subprocess.Popen([str(BINARY), "--telnet-port", str(self.port), "--relay-port", "0", "--http-port", "0",
                                        "--board", str(Path(self.folder.name) / "board.tsv")],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(60):
            try:
                reader, writer = await asyncio.open_connection("127.0.0.1", self.port)
                writer.close()
                await writer.wait_closed()
                return
            except OSError:
                await asyncio.sleep(.03)
        self.fail("C-only service did not start")

    async def asyncTearDown(self):
        for terminal in self.terminals:
            await terminal.close()
        self.process.terminate()
        self.process.wait(timeout=5)
        self.folder.cleanup()

    async def connect(self, nickname=None, encoding="cp949", slow=False):
        if slow:
            sock = socket.socket()
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
            sock.setblocking(False)
            await asyncio.get_running_loop().sock_connect(sock, ("127.0.0.1", self.port))
            reader, writer = await asyncio.open_connection(sock=sock, limit=2048)
        else:
            reader, writer = await asyncio.open_connection("127.0.0.1", self.port)
        terminal = Terminal(reader, writer, encoding)
        self.terminals.append(terminal)
        await terminal.expect("Nickname > ")
        if encoding != "cp949":
            await terminal.send("/encoding " + encoding)
            await terminal.expect("Nickname or command > ")
        if nickname:
            await terminal.send(nickname)
            await terminal.expect("선택 > ")
        return terminal

    async def enter_chat(self, terminal):
        await terminal.send("1")
        await terminal.expect()

    async def test_01_nickname_number_menu_and_users(self):
        """닉네임 접속과 1 2 3 0 번호 메뉴"""
        a = await self.connect("첫사용자")
        b = await self.connect("second")
        await a.send("2")
        users = (await a.expect()).decode(a.encoding)
        self.assertIn("첫사용자", users)
        self.assertIn("second", users)
        await a.send("3")
        self.assertIn(b"Board", await a.expect())
        await a.send("/menu")
        self.assertIn(b"Chat", await a.expect("선택 > "))
        await a.send("0")
        self.assertIn(b"Goodbye", await asyncio.wait_for(a.reader.read(), 4))
        await b.send("/who")
        self.assertNotIn("첫사용자", (await b.expect()).decode(b.encoding))

    async def test_02_two_terminal_korean_chat(self):
        """두 Telnet 연결의 CP949 한글 양방향 대화"""
        a, b = await self.connect("alice"), await self.connect("bob")
        await self.enter_chat(a)
        await self.enter_chat(b)
        await a.send("안녕하세요")
        self.assertIn("[alice] 안녕하세요", (await b.expect()).decode(b.encoding))
        await a.expect()
        await b.send("반갑습니다")
        self.assertIn("[bob] 반갑습니다", (await a.expect()).decode(a.encoding))

    async def test_03_split_and_coalesced_lines(self):
        """분할 수신과 여러 명령의 일괄 수신"""
        a = await self.connect("split")
        await self.enter_chat(a)
        packet = "나뉜 한글\r\n".encode("cp949")
        for chunk in (packet[:1], packet[1:3], packet[3:]):
            a.writer.write(chunk)
            await a.writer.drain()
            await asyncio.sleep(.01)
        self.assertIn("나뉜 한글", (await a.expect()).decode(a.encoding))
        a.writer.write(b"/who\r\n/menu\r\n")
        await a.writer.drain()
        self.assertIn(b"split", await a.expect())
        self.assertIn(b"Board", await a.expect("선택 > "))

    async def test_04_duplicate_nickname_retry(self):
        """중복 닉네임 거부 뒤 다른 이름으로 재접속"""
        await self.connect("same")
        b = await self.connect()
        await b.send("same")
        self.assertIn(b"already in use", await b.expect())
        await b.send("different")
        await b.expect("선택 > ")

    async def test_05_board_write_list_read_restart(self):
        """파일 게시판 작성 목록 조회 및 서버 재시작 복원"""
        a = await self.connect("작성자")
        await a.send("/post 한글 제목|서버에 저장한 본문")
        self.assertIn(b"Saved", await a.expect())
        b = await self.connect("reader")
        await b.send("3")
        self.assertIn("한글 제목", (await b.expect()).decode(b.encoding))
        await b.send("/read 1")
        self.assertIn("서버에 저장한 본문", (await b.expect()).decode(b.encoding))
        self.process.terminate()
        self.process.wait(timeout=5)
        await self.start_server()
        c = await self.connect("after-restart")
        await c.send("/read 1")
        saved = (await c.expect()).decode(c.encoding)
        self.assertIn("한글 제목", saved)
        self.assertIn("작성자", saved)
        self.assertIn("서버에 저장한 본문", saved)

    async def test_06_telnet_iac_and_crnul(self):
        """IAC 협상 분리와 CR NUL 줄 끝 처리"""
        a = await self.connect()
        a.writer.write(bytes([255,251,1,255,253,3,255,250,24,1,255,240]))
        a.writer.write(b"negotiated\r\x00")
        await a.writer.drain()
        menu = await a.expect("선택 > ")
        self.assertIn(bytes([255,254,1]), menu)
        self.assertIn(bytes([255,252,3]), menu)
        await a.send("/who")
        self.assertIn(b"negotiated", await a.expect())

    async def test_07_cp949_mixed_backspace(self):
        """한글 뒤 영문과 한글 자체의 백스페이스"""
        a = await self.connect("editing")
        await self.enter_chat(a)
        for typed, expected in [("한글A\bB", "한글B"), ("한글\b끝", "한끝")]:
            await a.send(typed)
            self.assertIn(expected, (await a.expect()).decode(a.encoding))

    async def test_08_utf8_terminal(self):
        """UTF8 단말의 한글 입력과 글자 단위 삭제"""
        a = await self.connect("유티에프", "utf-8")
        await self.enter_chat(a)
        await a.send("한글A\bB")
        self.assertIn("한글B", (await a.expect()).decode("utf-8"))

    async def test_09_euckr_terminal(self):
        """EUCKR 경계 변환과 CP949 사용자에게 전달"""
        a = await self.connect("euc", "euc-kr")
        b = await self.connect("cp949")
        await self.enter_chat(a)
        await a.send("한글 송수신")
        self.assertIn("한글 송수신", (await b.expect()).decode("cp949"))

    async def test_10_disconnect_and_partial_line_isolation(self):
        """연결 종료와 미완성 명령이 다른 사용자에게 영향 없음"""
        a, b = await self.connect("leaving"), await self.connect("staying")
        await self.enter_chat(b)
        a.writer.write(b"/say NOT-COMPLETE")
        await a.writer.drain()
        await a.close()
        await b.send("still-working")
        received = await b.expect()
        self.assertIn(b"still-working", received)
        self.assertNotIn(b"NOT-COMPLETE", received)

    async def test_11_oversize_line_isolated(self):
        """8KiB 초과 입력 연결만 종료"""
        a, b = await self.connect("oversize"), await self.connect("healthy")
        a.writer.write(b"x" * 9000)
        await a.writer.drain()
        with suppress(ConnectionResetError):
            await asyncio.wait_for(a.reader.read(), 4)
        await b.send("/say alive")
        self.assertIn(b"alive", await b.expect())

    async def test_12_invalid_encoding_and_size_rejected(self):
        """잘못된 인코딩과 본문 길이 제한 처리"""
        a = await self.connect("limits")
        await self.enter_chat(a)
        a.writer.write(b"\x81\x30\r\n")  # Invalid CP949, without Telnet's IAC byte.
        await a.writer.drain()
        self.assertIn(b"Invalid input encoding", await a.expect())
        await a.send("x" * 901)
        self.assertIn(b"900", await a.expect())
        await a.send("/post " + "t" * 181 + "|body")
        self.assertIn(b"180", await a.expect())
        await a.send("/read 999")
        self.assertIn(b"not found", await a.expect())

    async def test_13_slow_receiver_does_not_block_other_users(self):
        """느린 수신자의 송신 큐 초과가 다른 연결을 막지 않음"""
        slow = await self.connect("slow", slow=True)
        healthy = await self.connect("healthy")
        await self.enter_chat(healthy)
        async with asyncio.timeout(15):
            for _ in range(40):
                healthy.writer.write((b"x" * 900 + b"\r\n") * 8)
                await healthy.writer.drain()
                for _ in range(8):
                    await healthy.expect()
            await healthy.send("/who")
            users = await healthy.expect()
            self.assertIn(b"healthy", users)
            self.assertNotIn(b"slow\r\n", users)
            with suppress(ConnectionResetError):
                await slow.reader.read()

    async def test_14_invalid_port_and_help(self):
        """실행 옵션 도움말과 잘못된 포트 거부"""
        help_result = subprocess.run([str(BINARY), "--help"], capture_output=True)
        self.assertEqual(help_result.returncode, 0)
        self.assertIn(b"C process only", help_result.stdout)
        for value in ("2323oops", "-1", "65536"):
            result = subprocess.run([str(BINARY), "--telnet-port", value], capture_output=True)
            self.assertNotEqual(result.returncode, 0)

    async def test_15_capture_demo(self):
        """보고서용 실제 두 연결 대화와 게시판 출력 수집"""
        global DEMO_TRANSCRIPT
        a, b = await self.connect("terminal-A"), await self.connect("terminal-B")
        await self.enter_chat(a)
        await a.send("두 단말의 대화 시험")
        received = (await b.expect()).decode(b.encoding)
        await a.expect()
        await b.send("/post 14주차 진행 기록|C 서버의 게시판 저장 시험을 완료했습니다")
        saved = (await b.expect()).decode(b.encoding)
        await a.send("/read 1")
        post = (await a.expect()).decode(a.encoding)
        await a.send("/who")
        users = (await a.expect()).decode(a.encoding)
        DEMO_TRANSCRIPT = [
            {"title": "Terminal B receives the chat", "output": received},
            {"title": "Terminal B writes a post", "output": saved},
            {"title": "Terminal A reads post 1", "output": post},
            {"title": "Terminal A lists users", "output": users},
        ]
        self.assertIn("두 단말의 대화 시험", received)
        self.assertIn("게시판 저장 시험", post)


if __name__ == "__main__":
    unittest.main()
