"""Native managed-session lifecycle checks; run as root, outside QEMU."""
import concurrent.futures
import fcntl
import os
from pathlib import Path
import re
import resource
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest

ROOT=Path(__file__).resolve().parent
PROVIDERS=Path(os.environ.get("PROVIDER_DIR",ROOT/"dist")).resolve()
BINARY=Path(os.environ.get("PROVIDER_TEST_BINARY",PROVIDERS/"provider-host")).resolve()

@unittest.skipUnless(os.geteuid()==0,"managed worker sessions require root")
class Managed(unittest.TestCase):
    def setUp(self):
        self.temporary=tempfile.TemporaryDirectory(prefix="eloquence-managed-")
        self.root=Path(self.temporary.name)
        self.install=self.root/"install";self.install.mkdir()
        self.binary=self.install/"provider"
        shutil.copyfile(BINARY,self.binary);self.binary.chmod(0o755)
        self.run=self.root/"run/nls-speech";self.run.mkdir(parents=True)
        self.env=dict(os.environ,NLS_AUDIO_ROOT=str(self.root),NLS_SPEECH_RUN=str(self.run),RELOQ_WARM_TRACE="1")
        self.env.pop("RELOQ_WARM_SOCKET",None);self.env.pop("RELOQ_WARM_DISABLE",None)
        self.helpers={}
    def process_identity(self,pid):
        executable=os.stat(f"/proc/{pid}/exe")
        fields=Path(f"/proc/{pid}/stat").read_text().rsplit(")",1)[1].split()
        return executable.st_dev,executable.st_ino,fields[19]
    def tearDown(self):
        for pid,identity in self.helpers.items():
            try:
                if self.process_identity(pid)==identity:os.kill(pid,signal.SIGTERM)
            except (FileNotFoundError,ProcessLookupError,PermissionError):pass
        deadline=time.monotonic()+1
        while time.monotonic()<deadline:
            if not list(self.root.rglob("*.sock")):break
            time.sleep(.01)
        self.temporary.cleanup()
    def call(self,text=b"test",env=None,**kwargs):
        result=subprocess.run([str(self.binary),"synthesize","v1","190"],input=text,capture_output=True,env=env or self.env,timeout=8,**kwargs)
        self.assertEqual(result.returncode,0,result.stderr);self.assertEqual(result.stdout[:4],b"RIFF")
        match=re.search(rb"helper=(\d+)",result.stderr)
        if match:
            pid=int(match[1])
            try:self.helpers[pid]=self.process_identity(pid)
            except FileNotFoundError:pass
        return result
    def helper(self,result):
        match=re.search(rb"helper=(\d+)",result.stderr);self.assertIsNotNone(match,result.stderr)
        return int(match[1])
    def endpoint(self):
        paths=list((self.run/"eloquence").glob("*.sock"));self.assertEqual(len(paths),1)
        return paths[0]
    def wait_absent(self,path,seconds=3):
        deadline=time.monotonic()+seconds
        while path.exists() and time.monotonic()<deadline:time.sleep(.01)
        self.assertFalse(path.exists(),path)
    def stop(self,pid,path,signo=signal.SIGTERM):
        self.assertEqual(self.process_identity(pid),self.helpers[pid]);os.kill(pid,signo)
        if signo!=signal.SIGKILL:self.wait_absent(path)
    def cold(self):
        return self.call(env=dict(self.env,RELOQ_WARM_DISABLE="1")).stdout
    def test_generic_native_context_starts_and_reuses(self):
        environment=dict(self.env,BREAD_SPEECH_RUN=str(self.run))
        environment.pop("NLS_SPEECH_RUN")
        first=self.call(env=environment);second=self.call(env=environment)
        self.assertEqual(self.helper(first),self.helper(second))
        self.assertRegex(second.stderr,rb"warm reused=1 helper=\d+")
        self.assertEqual(first.stdout,self.cold())
    def test_generic_context_takes_precedence(self):
        native=self.root/"native-run";native.mkdir(mode=0o700)
        result=self.call(env=dict(self.env,BREAD_SPEECH_RUN=str(native)))
        self.helper(result)
        self.assertTrue((native/"eloquence").is_dir())
        self.assertFalse((self.run/"eloquence").exists())
    def test_01_worker_starts_and_reuses(self):
        first=self.call();second=self.call()
        self.assertEqual(first.stdout,second.stdout)
        self.assertRegex(second.stderr,rb"warm reused=1 helper=\d+")
        directory=self.run/"eloquence"
        self.assertEqual(directory.stat().st_mode&0o777,0o700)
        self.assertEqual(directory.stat().st_uid,0)
        self.assertEqual(first.stdout,self.cold())
    def test_02_ordinary_cli_and_disable_remain_cold(self):
        ordinary=dict(self.env);ordinary.pop("NLS_SPEECH_RUN")
        result=self.call(env=ordinary);self.assertNotIn(b"helper=",result.stderr)
        self.assertFalse((self.run/"eloquence").exists())
        disabled=self.call(env=dict(self.env,RELOQ_WARM_DISABLE="1"))
        self.assertNotIn(b"helper=",disabled.stderr)
        self.assertEqual(disabled.stdout,result.stdout)
        self.assertFalse((self.run/"eloquence").exists())
    def test_03_concurrent_startup_is_single_helper(self):
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            results=list(pool.map(lambda _:self.call(),range(8)))
        self.assertEqual(len({self.helper(r) for r in results}),1)
        self.assertEqual(len({r.stdout for r in results}),1)
        self.assertEqual(len(list((self.run/"eloquence").glob("*.sock"))),1)
    def test_04_restart_after_graceful_exit_and_crash(self):
        first=self.call();pid=self.helper(first);path=self.endpoint()
        self.stop(pid,path)
        second=self.call();other=self.helper(second);self.assertNotEqual(other,pid)
        self.assertEqual(second.stdout,first.stdout)
        stale=self.endpoint();inode=stale.stat().st_ino
        self.stop(other,stale,signal.SIGKILL);time.sleep(.03)
        third=self.call();self.assertNotEqual(self.helper(third),other)
        self.assertEqual(third.stdout,first.stdout)
        self.assertNotEqual(self.endpoint().stat().st_ino,inode)
    def test_05_restart_after_idle_expiry(self):
        first=self.call();pid=self.helper(first);path=self.endpoint()
        self.wait_absent(path,125)
        second=self.call();self.assertNotEqual(self.helper(second),pid)
        self.assertEqual(second.stdout,first.stdout)
    def test_06_unsafe_directories_and_symlinks_fall_back(self):
        link=self.root/"run-link";link.symlink_to(self.run,target_is_directory=True)
        result=self.call(env=dict(self.env,NLS_SPEECH_RUN=str(link)))
        self.assertNotIn(b"helper=",result.stderr)
        self.assertFalse((self.run/"eloquence").exists())
        self.run.chmod(0o777)
        self.assertNotIn(b"helper=",self.call().stderr)
        self.run.chmod(0o755)
        private=self.run/"eloquence";private.mkdir(mode=0o755)
        self.assertNotIn(b"helper=",self.call().stderr)
        self.assertEqual(private.stat().st_mode&0o777,0o755)
    def test_07_unsafe_startup_locks_are_not_modified(self):
        directory=self.run/"eloquence";directory.mkdir(mode=0o700)
        sentinel=self.root/"sentinel";sentinel.write_bytes(b"keep");sentinel.chmod(0o600)
        lock=directory/"startup.lock";lock.symlink_to(sentinel)
        self.assertNotIn(b"helper=",self.call().stderr)
        self.assertEqual(sentinel.read_bytes(),b"keep")
        lock.unlink();os.link(sentinel,lock)
        self.assertNotIn(b"helper=",self.call().stderr)
        self.assertEqual(sentinel.read_bytes(),b"keep")
        lock.unlink();lock.write_bytes(b"lock");lock.chmod(0o644)
        self.assertNotIn(b"helper=",self.call().stderr)
        self.assertEqual(lock.read_bytes(),b"lock")
    def test_08_live_foreign_endpoint_is_not_retired(self):
        first=self.call();pid=self.helper(first);path=self.endpoint();self.stop(pid,path)
        foreign=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM);foreign.bind(str(path));path.chmod(0o700);foreign.listen(4);foreign.settimeout(.1)
        stop=threading.Event()
        def accept():
            while not stop.is_set():
                try:connection,_=foreign.accept()
                except socket.timeout:continue
                with connection:connection.recv(1)
        thread=threading.Thread(target=accept);thread.start()
        inode=path.stat().st_ino
        try:
            result=self.call();self.assertNotIn(b"helper=",result.stderr)
            self.assertEqual(result.stdout,first.stdout)
            self.assertEqual(path.stat().st_ino,inode)
            self.assertTrue(thread.is_alive())
        finally:
            stop.set();thread.join(timeout=2);foreign.close();path.unlink()
    def test_09_regular_or_symlink_socket_entries_are_preserved(self):
        first=self.call();pid=self.helper(first);path=self.endpoint();self.stop(pid,path)
        path.write_bytes(b"unrelated")
        self.assertNotIn(b"helper=",self.call().stderr);self.assertEqual(path.read_bytes(),b"unrelated")
        path.unlink();target=self.root/"target";target.write_bytes(b"safe");path.symlink_to(target)
        self.assertNotIn(b"helper=",self.call().stderr);self.assertTrue(path.is_symlink())
        self.assertEqual(target.read_bytes(),b"safe");path.unlink()
    def test_10_atomic_replacement_and_removal_retire_old_image(self):
        first=self.call();old=self.helper(first);old_path=self.endpoint()
        replacement=self.install/"replacement";shutil.copyfile(self.binary,replacement);replacement.chmod(0o755);os.utime(replacement,(0,0))
        os.replace(replacement,self.binary)
        second=self.call();self.assertNotEqual(self.helper(second),old);self.assertEqual(second.stdout,first.stdout)
        self.wait_absent(old_path)
        current=self.endpoint();self.binary.unlink();self.wait_absent(current)
        shutil.copyfile(BINARY,self.binary);self.binary.chmod(0o755)
        self.assertEqual(self.call().stdout,first.stdout)
    def test_11_cleanup_does_not_unlink_replacement_inode(self):
        first=self.call();pid=self.helper(first);path=self.endpoint()
        path.unlink();path.write_bytes(b"foreign replacement")
        os.kill(pid,signal.SIGTERM);time.sleep(.15)
        self.assertEqual(path.read_bytes(),b"foreign replacement");path.unlink()
    def test_12_no_cold_replay_after_partial_dispatch(self):
        initial=self.call();pid=self.helper(initial)
        process=subprocess.Popen([str(self.binary),"synthesize","v1","190"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,env=self.env)
        process.stdin.write(b"The long voice keeps reading words. "*350);process.stdin.close()
        prefix=process.stdout.read(44);self.assertEqual(prefix[:4],b"RIFF")
        os.kill(pid,signal.SIGKILL)
        data=prefix+process.stdout.read();process.wait(timeout=3)
        self.assertEqual(process.returncode,1,process.stderr.read())
        process.stdout.close();process.stderr.close()
        self.assertEqual(data.count(b"RIFF"),1)
        self.assertEqual(self.call().stdout,initial.stdout)
    def test_13_bootstrap_closes_inherited_high_descriptors(self):
        base=os.open("/dev/null",os.O_RDONLY)
        high=fcntl.fcntl(base,fcntl.F_DUPFD_CLOEXEC,512);os.close(base)
        def lower_limit():resource.setrlimit(resource.RLIMIT_NOFILE,(64,64))
        try:
            result=self.call(pass_fds=(high,),preexec_fn=lower_limit);pid=self.helper(result)
            self.assertFalse(Path(f"/proc/{pid}/fd/{high}").exists())
        finally:os.close(high)
    def test_14_long_roots_are_not_truncated(self):
        long=self.root
        for i in range(5):long=long/("long-path-"+str(i)+"x"*35);long.mkdir()
        run=long/"run/nls-speech";run.mkdir(parents=True)
        environment=dict(self.env,NLS_SPEECH_RUN=str(run))
        result=self.call(env=environment);self.helper(result)
        self.assertTrue(list((run/"eloquence").glob("*.sock")))
        invalid=dict(self.env,NLS_SPEECH_RUN="/"+"x"*4096)
        self.assertNotIn(b"helper=",self.call(env=invalid).stderr)
    def test_15_build_identity_greeting_and_zero_mtime_replacement(self):
        first=self.call();path=self.endpoint()
        with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as connection:
            connection.connect(str(path));header=b""
            while len(header)<16:header+=connection.recv(16-len(header))
            magic,version,build_size,root_size=struct.unpack("!4I",header)
            self.assertEqual((magic,version),(0x524c5131,2));self.assertEqual(build_size,64)
            body=b""
            while len(body)<build_size+root_size:body+=connection.recv(build_size+root_size-len(body))
            build=body[:build_size];self.assertRegex(build,rb"^[a-f0-9]{64}$")
            self.assertEqual(body[build_size:],str(self.root).encode())
        data=self.binary.read_bytes();self.assertIn(build,data)
        changed=b"f"*64 if build!=b"f"*64 else b"e"*64
        replacement=self.install/"changed";replacement.write_bytes(data.replace(build,changed));replacement.chmod(0o755);os.utime(replacement,(0,0))
        self.assertEqual(replacement.stat().st_size,self.binary.stat().st_size);os.replace(replacement,self.binary)
        second=self.call();self.assertEqual(second.stdout,first.stdout)
        self.assertNotEqual(self.helper(second),self.helper(first));self.wait_absent(path);self.assertNotEqual(self.endpoint().name,path.name)
    def test_16_foreign_lifetime_lock_is_not_signaled_or_unlinked(self):
        first=self.call();pid=self.helper(first);path=self.endpoint();self.stop(pid,path)
        lock=next((self.run/"eloquence").glob("lifetime-*.lock"))
        inode=lock.stat().st_ino
        with lock.open("r+b") as held:
            fcntl.flock(held,fcntl.LOCK_EX)
            self.assertNotIn(b"helper=",self.call().stderr)
            self.assertEqual(lock.stat().st_ino,inode)
            with lock.open("r+b") as other:
                with self.assertRaises(BlockingIOError):fcntl.flock(other,fcntl.LOCK_EX|fcntl.LOCK_NB)
        self.assertIn(b"helper=",self.call().stderr)

    def test_17_replacement_cancels_active_image_without_replay(self):
        initial=self.call();old=self.helper(initial);old_path=self.endpoint()
        process=subprocess.Popen([str(self.binary),"synthesize","v1","190"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,env=self.env)
        process.stdin.write(b"The long voice keeps reading words. "*350);process.stdin.close()
        prefix=process.stdout.read(44);self.assertEqual(prefix[:4],b"RIFF")
        replacement=self.install/"active-replacement"
        shutil.copyfile(self.binary,replacement);replacement.chmod(0o755);os.utime(replacement,(0,0))
        os.replace(replacement,self.binary)
        data=prefix+process.stdout.read();process.wait(timeout=3)
        self.assertEqual(process.returncode,1,process.stderr.read())
        process.stdout.close();process.stderr.close()
        self.assertEqual(data.count(b"RIFF"),1)
        self.wait_absent(old_path)
        result=self.call();self.assertNotEqual(self.helper(result),old)
        self.assertEqual(result.stdout,initial.stdout)

if __name__=="__main__":unittest.main(verbosity=2)
