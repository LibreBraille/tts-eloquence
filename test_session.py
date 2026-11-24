"""Warm-session protocol, audio and cancellation checks on the host provider.

PROVIDER_DIR is the build.sh output directory (default: ./dist). PROVIDER_TEST_BINARY
selects another executable; SESSION_TEST_REFERENCE a reference to compare audio with."""
import array
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest

HERE = Path(__file__).resolve().parent
PROVIDERS = Path(os.environ.get("PROVIDER_DIR", HERE / "dist")).resolve()
BINARY = Path(os.environ.get("PROVIDER_TEST_BINARY", PROVIDERS / "provider-host"))
REFERENCE = Path(os.environ.get("SESSION_TEST_REFERENCE", BINARY))
MAGIC = 0x524C5131


class Warm(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="reloq-warm-test-")
        cls.root = Path(cls.directory.name)
        cls.path = str(cls.root / "warm.sock")
        cls.env = dict(os.environ, NLS_AUDIO_ROOT=str(cls.root),
                       RELOQ_WARM_SOCKET=cls.path, RELOQ_WARM_TRACE="1")
        cls.server = subprocess.Popen([str(BINARY), "serve", cls.path, "30"],
                                      env=cls.env, stdin=subprocess.DEVNULL,
                                      stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        cls.wait_socket(cls.path, cls.server)

    @staticmethod
    def wait_socket(path, process):
        deadline = time.monotonic() + 5
        while not Path(path).exists():
            if process.poll() is not None:
                raise AssertionError(("server startup", process.returncode, process.stderr.read()))
            assert time.monotonic() < deadline
            time.sleep(.005)

    @classmethod
    def tearDownClass(cls):
        cls.server.terminate()
        _, error = cls.server.communicate(timeout=5)
        assert cls.server.returncode == 0, error
        cls.directory.cleanup()

    def setUp(self):
        self.config = self.root / "opt/etc/bread-speech/engines/openevv.conf"
        self.config.unlink(missing_ok=True)

    def call(self, *args, text=b"test", binary=BINARY):
        result = subprocess.run([str(binary), *args], input=text, capture_output=True,
                                env=dict(self.env, RELOQ_WARM_DISABLE="1") if binary == REFERENCE and binary != BINARY else self.env, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def audio(self, text=b"test", voice="v1", rate="190"):
        result = self.call("synthesize", voice, rate, text=text)
        self.assertEqual(result.stdout[:4], b"RIFF")
        self.assertEqual(result.stdout[8:12], b"WAVE")
        self.assertGreater(len(result.stdout), 100)
        return result

    def expected(self, text=b"test", voice="v1", rate="190"):
        environment = dict(self.env, RELOQ_WARM_DISABLE="1")
        result = subprocess.run([str(REFERENCE), "synthesize", voice, rate], input=text,
                                capture_output=True, env=environment, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def option(self, key, value):
        self.call("option-set", key, value)

    def connect(self):
        connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        connection.settimeout(5)
        connection.connect(self.path)
        header = b""
        while len(header) < 16:
            header += connection.recv(16 - len(header))
        magic, version, build_size, root_size = struct.unpack("!4I", header)
        self.assertEqual((magic, version), (MAGIC, 2))
        self.assertLessEqual(build_size, 64)
        self.assertLess(root_size, 4096)
        greeting = b""
        while len(greeting) < build_size + root_size:
            greeting += connection.recv(build_size + root_size - len(greeting))
        self.assertEqual(greeting[build_size:], str(self.root).encode())
        return connection

    def header(self, voice=b"v1", text=b"test", rate=190, prefix=None):
        if prefix is None:
            prefix = str(self.root).encode()
        return struct.pack("!6I", MAGIC, 2, len(voice), rate, len(text), len(prefix)), voice + prefix + text

    def raw(self, header, body, rights=(), fragmented=False, body_rights=()):
        with self.connect() as connection, tempfile.TemporaryFile() as output:
            descriptors = [output.fileno()] if rights == "output" else list(rights)
            control = [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", descriptors))] if descriptors else []
            if fragmented:
                connection.sendmsg([header[:1]], control)
                for byte in header[1:]:
                    connection.sendall(bytes([byte]))
                    time.sleep(.001)
            else:
                connection.sendmsg([header], control)
            try:
                if body_rights:
                    connection.sendmsg([body], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", body_rights))])
                else:
                    for start in range(0, len(body), 3):
                        connection.sendall(body[start:start + 3])
            except BrokenPipeError:
                pass  # An invalid header can be rejected before its body arrives.
            response = b""
            while len(response) < 16:
                part = connection.recv(16 - len(response))
                self.assertTrue(part)
                response += part
            output.seek(0)
            return struct.unpack("!4I", response), output.read()

    def counts(self):
        return (len(list(Path(f"/proc/{self.server.pid}/fd").iterdir())),
                len(list(Path(f"/proc/{self.server.pid}/task").iterdir())))

    def test_01_reuse_and_repeated_wav(self):
        expected = self.expected()
        first = self.audio()
        second = self.audio()
        self.assertEqual(first.stdout, expected)
        self.assertEqual(second.stdout, expected)
        self.assertIn(b"reused=1", second.stderr)
        for _ in range(8):
            self.assertEqual(self.audio().stdout, expected)
        self.assertEqual(self.call("schema").stdout, self.call("schema", binary=REFERENCE).stdout)
        self.assertEqual(self.call("option-values").stdout, self.call("option-values", binary=REFERENCE).stdout)

    def test_02_setting_clear_voice_rate_and_nullable(self):
        changes = [
            ("pitch", "80"), ("pitch", ""), ("pitch_hz", "160"), ("pitch_hz", ""),
            ("volume", "35"), ("volume", ""), ("head_size", "35"), ("head_size", ""),
            ("eq_enabled", "1"), ("eq_low", "5"), ("eq_enabled", "0"),
            ("sample_rate", "22050"), ("sample_rate", "11025"),
            ("rate_mode", "native"), ("native_speed", "110"),
            ("rate_mode", "wpm"), ("exact_wpm", "220"), ("rate_mode", "common"),
        ]
        for key, value in changes:
            self.option(key, value)
            result = self.audio()
            self.assertEqual(result.stdout, self.expected(), (key, value))
            self.assertIn(b"reused=0", result.stderr)
            self.assertIn(b"reused=1", self.audio().stderr)
        for voice, text in (("v2", b"test"), ("de-DE-v1", b"Guten Tag."), ("v1", b"test")):
            self.assertEqual(self.audio(text, voice, "205").stdout, self.expected(text, voice, "205"))

    def test_03_dictionary_content_change(self):
        dictionary = self.root / "personal.dic"
        dictionary.write_text("CacheWord\tbanana\n")
        self.option("dictionary_main", "/personal.dic")
        first = self.audio(b"CacheWord.")
        self.assertEqual(first.stdout, self.expected(b"CacheWord."))
        self.assertIn(b"reused=1", self.audio(b"CacheWord.").stderr)
        previous = dictionary.stat()
        dictionary.write_text("CacheWord\torange\n")
        os.utime(dictionary, ns=(previous.st_atime_ns, previous.st_mtime_ns))
        changed = self.audio(b"CacheWord.")
        self.assertEqual(changed.stdout, self.expected(b"CacheWord."))
        self.assertNotEqual(first.stdout, changed.stdout)
        self.assertIn(b"reused=0", changed.stderr)
        self.option("dictionary_main", "")
        self.assertEqual(self.audio(b"CacheWord.").stdout, self.expected(b"CacheWord."))

    def test_04_fragmented_frames_and_fd_lifetime(self):
        header, body = self.header()
        response, audio = self.raw(header, body, rights="output", fragmented=True)
        self.assertEqual(response[0:2], (MAGIC, 0))
        self.assertEqual(audio, self.expected())
        self.assertEqual(self.audio().stdout, audio)

    def test_05_invalid_frames_and_descriptors(self):
        self.audio()
        baseline = self.counts()
        header, body = self.header()
        cases = [
            (struct.pack("!6I", 0, 2, 2, 190, 4, len(str(self.root))), body),
            (struct.pack("!6I", MAGIC, 99, 2, 190, 4, len(str(self.root))), body),
            (struct.pack("!6I", MAGIC, 2, 40, 190, 4, 0), b""),
            (struct.pack("!6I", MAGIC, 2, 2, 79, 4, 0), b""),
            (struct.pack("!6I", MAGIC, 2, 2, 190, 16385, 0), b""),
            self.header(voice=b"xx"),
            self.header(prefix=b"/wrong-root"),
            self.header(text=b"\xff"),
            self.header(voice=b"v\0"),
        ]
        for frame, payload in cases:
            response, audio = self.raw(frame, payload, rights="output")
            self.assertEqual(response[1], 2)
            self.assertEqual(audio, b"")
        response, _ = self.raw(header, body)
        self.assertEqual(response[1], 2)
        with open("/dev/null", "wb") as extra:
            response, _ = self.raw(header, body, rights=[extra.fileno(), extra.fileno()])
            self.assertEqual(response[1], 2)
            response, _ = self.raw(header, body, rights=[extra.fileno()], body_rights=[extra.fileno()])
            self.assertEqual(response[1], 2)
            response, _ = self.raw(header, body, rights=[extra.fileno()] * 32)
            self.assertEqual(response[1], 2)
            self.assertGreaterEqual(os.fstat(extra.fileno()).st_mode, 0)
        with open("/dev/null", "rb") as readonly:
            response, _ = self.raw(header, body, rights=[readonly.fileno()])
            self.assertEqual(response[1], 2)
        time.sleep(.03)
        self.assertEqual(self.counts(), baseline)
        self.assertEqual(self.audio().stdout, self.expected())

    def test_06_partial_disconnect_and_deadline(self):
        self.audio()
        baseline = self.counts()
        header, _ = self.header()
        with tempfile.TemporaryFile() as output:
            with self.connect() as connection:
                connection.sendmsg([header[:3]], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [output.fileno()]))])
            time.sleep(.03)
            self.assertEqual(os.fstat(output.fileno()).st_size, 0)
        with self.connect() as connection:
            connection.sendall(header[:2])
            started = time.monotonic()
            response = connection.recv(16)
            self.assertEqual(struct.unpack("!4I", response)[1], 2)
            self.assertLess(time.monotonic() - started, 4)
        time.sleep(.03)
        self.assertEqual(self.counts(), baseline)

    def test_07_cancel_disconnect_then_clean_next_request(self):
        expected = self.expected()
        self.audio()
        baseline = self.counts()
        for _ in range(12):
            process = subprocess.Popen([str(BINARY), "synthesize", "v1", "190"],
                                       stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE, env=self.env)
            process.stdin.write(b"The long voice keeps reading words. " * 350)
            process.stdin.close()
            self.assertEqual(process.stdout.read(44)[:4], b"RIFF")
            started = time.monotonic()
            process.terminate()
            process.wait(timeout=2)
            process.stdout.close()
            process.stderr.close()
            result = self.audio()
            self.assertEqual(result.stdout, expected)
            self.assertLess(time.monotonic() - started, 2)
        time.sleep(.03)
        self.assertEqual(self.counts(), baseline)
        self.assertIn(b"reused=1", self.audio().stderr)

    def test_08_idle_exit_and_socket_permissions(self):
        path = str(self.root / "idle.sock")
        process = subprocess.Popen([str(BINARY), "serve", path, "1"], env=self.env,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.wait_socket(path, process)
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o700)
        process.wait(timeout=3)
        self.assertEqual(process.returncode, 0, process.stderr.read())
        process.stderr.close()
        self.assertFalse(Path(path).exists())
        unsafe = self.root / "unsafe"
        unsafe.mkdir(exist_ok=True)
        unsafe.chmod(0o777)
        result = subprocess.run([str(BINARY), "serve", str(unsafe / "s")], capture_output=True)
        self.assertEqual(result.returncode, 2)

    def test_09_stop_server_during_active_request(self):
        path = str(self.root / "stop.sock")
        server = subprocess.Popen([str(BINARY), "serve", path, "30"], env=self.env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.wait_socket(path, server)
        environment = dict(self.env, RELOQ_WARM_SOCKET=path)
        client = subprocess.Popen([str(BINARY), "synthesize", "v1", "190"],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, env=environment)
        client.stdin.write(b"The long voice keeps reading words. " * 350)
        client.stdin.close()
        self.assertEqual(client.stdout.read(44)[:4], b"RIFF")
        server.terminate()
        server.wait(timeout=3)
        client.wait(timeout=3)
        client.stdout.close()
        client.stderr.close()
        server.stderr.close()
        self.assertEqual(server.returncode, 0)
        self.assertFalse(Path(path).exists())

    def test_10_latency_observation(self):
        rows = []
        for _ in range(6):
            started = time.monotonic()
            process = subprocess.Popen([str(BINARY), "synthesize", "v1", "190"],
                                       stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE, env=self.env)
            process.stdin.write(b"test")
            process.stdin.close()
            self.assertEqual(process.stdout.read(44)[:4], b"RIFF")
            self.assertTrue(process.stdout.read(2))
            first = time.monotonic() - started
            remaining = process.stdout.read()
            process.wait(timeout=5)
            self.assertEqual(process.returncode, 0, process.stderr.read())
            process.stdout.close()
            process.stderr.close()
            rows.append(round(first * 1000, 3))
            self.assertTrue(remaining)
        print("Warm client first PCM milliseconds:", rows, flush=True)


    def test_11_all_53_setting_values(self):
        import importlib.util
        location = str(HERE / "test_pcm_parity.py")
        spec = importlib.util.spec_from_file_location("pcm_parity", location)
        parity = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(parity)
        (self.root / "dictionary.dic").write_text("CacheWord\tbanana\n")
        self.assertEqual(len(parity.CHANGES), 53)
        for key, value in parity.CHANGES.items():
            self.config.unlink(missing_ok=True)
            self.audio()
            if key.startswith("eq_filter") or key in ("eq_low", "eq_mid", "eq_high"):
                self.option("eq_enabled", "1")
            if key == "native_speed":
                self.option("rate_mode", "native")
            if key == "exact_wpm":
                self.option("rate_mode", "wpm")
            self.option(key, value)
            audio = self.audio(b"The CacheWord voice reads 123 words.")
            self.assertEqual(audio.stdout, self.expected(b"The CacheWord voice reads 123 words."), key)
            self.assertIn(b"reused=0", audio.stderr)
            self.assertIn(b"reused=1", self.audio(b"The CacheWord voice reads 123 words.").stderr)


    def test_12_output_closed_concurrent_requests_and_invalid_voice(self):
        self.audio()
        baseline = self.counts()
        header, body = self.header()
        output, writer = os.pipe()
        os.close(output)
        with self.connect() as connection:
            connection.sendmsg([header], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [writer]))])
            os.close(writer)
            connection.sendall(body)
            response = connection.recv(16)
            self.assertEqual(struct.unpack("!4I", response)[1], 1)
        self.assertEqual(self.audio().stdout, self.expected())
        import concurrent.futures
        texts = [b"First request is different.", b"The second request has other words."]
        expected = [self.expected(text) for text in texts]
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            actual = list(pool.map(lambda text: self.audio(text).stdout, texts))
        self.assertEqual(actual, expected)
        invalid = subprocess.run([str(BINARY), "synthesize", "bogus", "190"],
                                 input=b"test", capture_output=True, env=self.env)
        self.assertEqual(invalid.returncode, 2)
        self.assertEqual(invalid.stdout, b"")
        time.sleep(.03)
        self.assertEqual(self.counts(), baseline)

    def test_13_preoutput_cancel_dictionary_failure_and_maximum_input(self):
        self.audio()
        baseline = self.counts()
        header, body = self.header(text=b"The long voice keeps reading words. " * 350)
        with tempfile.TemporaryFile() as output:
            with self.connect() as connection:
                connection.sendmsg([header], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [output.fileno()]))])
                connection.sendall(body)
            time.sleep(.05)
        self.assertEqual(self.audio().stdout, self.expected())
        dictionary = self.root / "temporary.dic"
        dictionary.write_text("CacheWord\tbanana\n")
        self.option("dictionary_main", "/temporary.dic")
        self.audio()
        dictionary.unlink()
        result = subprocess.run([str(BINARY), "synthesize", "v1", "190"],
                                input=b"test", capture_output=True, env=self.env)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, b"")
        dictionary.write_text("CacheWord\torange\n")
        self.assertEqual(self.audio(b"CacheWord.").stdout, self.expected(b"CacheWord."))
        self.option("dictionary_main", "")
        self.option("process_tags", "1")
        tag = bytes([96])
        for text in (tag + b"vb80 test", b"test " + tag + b"vb50 test", b" " * 16380 + b"test"):
            self.assertEqual(self.audio(text).stdout, self.expected(text))
            self.assertEqual(self.audio().stdout, self.expected())
        oversized = subprocess.run([str(BINARY), "synthesize", "v1", "190"],
                                   input=b" " * 16385, capture_output=True, env=self.env)
        self.assertEqual(oversized.returncode, 2)
        time.sleep(.03)
        self.assertEqual(self.counts(), baseline)

    def test_14_idle_shutdown_has_bounded_poll_race(self):
        for number in range(8):
            path = str(self.root / f"race-{number}.sock")
            process = subprocess.Popen([str(BINARY), "serve", path, "30"], env=self.env,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            self.wait_socket(path, process)
            started = time.monotonic()
            process.terminate()
            process.wait(timeout=1)
            self.assertEqual(process.returncode, 0, process.stderr.read())
            process.stderr.close()
            self.assertLess(time.monotonic() - started, 1)
            self.assertFalse(Path(path).exists())


    def test_15_age_finishes_healthy_backpressured_job(self):
        path = str(self.root / "age.sock")
        text = b"The long voice keeps reading words. " * 350
        expected = self.expected(text)
        server = subprocess.Popen([str(BINARY), "serve", path, "30", "1"], env=self.env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.wait_socket(path, server)
        environment = dict(self.env, RELOQ_WARM_SOCKET=path)
        client = subprocess.Popen([str(BINARY), "synthesize", "v1", "190"],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, env=environment)
        client.stdin.write(text)
        client.stdin.close()
        prefix = client.stdout.read(44)
        self.assertEqual(prefix[:4], b"RIFF")
        time.sleep(1.2)  # Cross age while output backpressure holds a healthy job.
        data = prefix + client.stdout.read()
        client.wait(timeout=5)
        self.assertEqual(client.returncode, 0, client.stderr.read())
        client.stdout.close()
        client.stderr.close()
        self.assertEqual(data, expected)
        server.wait(timeout=3)
        self.assertEqual(server.returncode, 0, server.stderr.read())
        server.stderr.close()
        self.assertFalse(Path(path).exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
