#!/usr/bin/env python3
"""Exercise the production Kermit receiver, including a real sender if installed."""
import argparse
import os
from pathlib import Path
import pty
import select
import shutil
import subprocess
import tempfile
import tty
import unittest

ROOT = Path(__file__).resolve().parents[3]
PARAMETERS = b'~! @-#&1'


def packet(sequence, kind, data=b''):
    body = bytes([len(data) + 35, sequence + 32]) + kind + data
    total = sum(body)
    return b'\x01' + body + bytes([32 + ((total + ((total & 192) >> 6)) & 63)]) + b'\r'


def quote(data):
    encoded = bytearray()
    for ch in data:
        if ch & 128:
            encoded.append(ord('&'))
            ch &= 127
        if ch < 32 or ch == 127:
            encoded.extend((ord('#'), ch ^ 64))
        elif ch in b'#&':
            encoded.extend((ord('#'), ch))
        else:
            encoded.append(ch)
    return bytes(encoded)


class ReceiveTests(unittest.TestCase):
    executable = None

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.peer = subprocess.Popen([self.executable], cwd=self.root,
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, bufsize=0)
        self.addCleanup(self.stop)

    def stop(self):
        if self.peer.poll() is None:
            self.peer.kill()
        self.peer.wait(timeout=3)
        for stream in (self.peer.stdin, self.peer.stdout, self.peer.stderr):
            if stream:
                stream.close()

    def receive(self):
        result = bytearray()
        while not result.endswith(b'\r'):
            self.assertTrue(select.select([self.peer.stdout], [], [], 3)[0],
                            f'no reply: {result!r}')
            byte = self.peer.stdout.read(1)
            self.assertTrue(byte, f'closed: {result!r}')
            result.extend(byte)
        self.assertEqual(bytes(result), packet(result[2] - 32, result[3:4], result[4:-2]))
        return bytes(result)

    def send(self, sequence, kind, data=b'', reply=b'Y'):
        self.peer.stdin.write(packet(sequence, kind, data))
        response = self.receive()
        self.assertEqual(response[3:4], reply)
        if reply != b'E':
            self.assertEqual(response[2], sequence + 32)
        return response

    def init(self):
        ack = self.send(0, b'S', PARAMETERS)
        self.assertTrue(ack[4:-2].startswith(b'~% @-#&1'))
        return ack

    def finish(self, sequence):
        self.send(sequence, b'B')
        self.peer.stdin.close()
        self.assertEqual(self.peer.wait(timeout=4), 0)

    def test_binary_batch_retry_and_sequence_wrap(self):
        init_ack = self.init()
        self.assertEqual(self.send(0, b'S', PARAMETERS), init_ack)
        self.send(1, b'F', b'ALL.BIN')
        source = bytes(range(256)) * 12
        sequence = 2
        chunks = [source[i:i + 24] for i in range(0, len(source), 24)]
        for i, chunk in enumerate(chunks):
            encoded = quote(chunk)
            if i == 0:
                damaged = bytearray(packet(sequence, b'D', encoded))
                damaged[-2] ^= 1
                self.peer.stdin.write(damaged)
                self.assertEqual(self.receive()[3:4], b'N')
                self.peer.stdin.write(packet((sequence + 1) & 63, b'D', encoded))
                self.assertEqual(self.receive()[2:4], bytes([sequence + 32]) + b'N')
            ack = self.send(sequence, b'D', encoded)
            if i == 3:
                self.assertEqual(self.send(sequence, b'D', encoded), ack)
            sequence = (sequence + 1) & 63
        self.send(sequence, b'Z')
        self.assertEqual((self.root / 'ALL.BIN').read_bytes(), source)
        sequence = (sequence + 1) & 63
        self.send(sequence, b'F', b'EMPTY')
        sequence = (sequence + 1) & 63
        self.send(sequence, b'Z')
        sequence = (sequence + 1) & 63
        final = self.send(sequence, b'B')
        self.assertEqual(self.send(sequence, b'B'), final)
        self.assertEqual(self.send(sequence, b'B'), final)
        self.peer.stdin.close()
        self.assertEqual(self.peer.wait(timeout=4), 0)
        self.assertEqual((self.root / 'EMPTY').read_bytes(), b'')

    def test_discard_and_cancel_remove_partial_file(self):
        self.init()
        self.send(1, b'F', b'DROP.BIN')
        self.send(2, b'D', b'partial')
        self.send(3, b'Z', b'D')
        self.assertFalse((self.root / 'DROP.BIN').exists())
        self.send(4, b'F', b'ABORT.BIN')
        self.send(5, b'D', b'partial')
        self.peer.stdin.write(b'\x03\x03\x03')
        self.assertEqual(self.receive()[3:4], b'E')
        self.assertEqual(self.peer.wait(timeout=3), 1)
        self.assertFalse((self.root / 'ABORT.BIN').exists())

    def test_reject_paths_and_existing_file(self):
        (self.root / 'KEEP.BIN').write_bytes(b'original')
        self.init()
        self.send(1, b'F', b'KEEP.BIN', reply=b'E')
        self.assertEqual(self.peer.wait(timeout=3), 1)
        self.assertEqual((self.root / 'KEEP.BIN').read_bytes(), b'original')

    def test_reject_directory_traversal(self):
        self.init()
        self.send(1, b'F', b'../BAD.BIN', reply=b'E')
        self.assertEqual(self.peer.wait(timeout=3), 1)
        self.assertEqual(list(self.root.iterdir()), [])

    def test_malformed_quote_removes_partial_file(self):
        self.init()
        self.send(1, b'F', b'BAD.BIN')
        self.send(2, b'D', b'abc&', reply=b'E')
        self.assertEqual(self.peer.wait(timeout=3), 1)
        self.assertFalse((self.root / 'BAD.BIN').exists())

    def test_unquoted_eight_bit_data_and_resynchronization(self):
        self.send(0, b'S', b'~! @-#N1')
        self.send(1, b'F', b'RAW.BIN')
        self.peer.stdin.write(b'noise\x01\x00')
        self.assertEqual(self.receive()[3:4], b'N')
        content = b'\x80\xff##&~'
        self.send(2, b'D', content)
        self.send(3, b'Z')
        self.finish(4)
        self.assertEqual((self.root / 'RAW.BIN').read_bytes(), b'\x80\xff#&~')

    def test_negotiated_quote_prefixes(self):
        ack = self.send(0, b'S', b'~! @-!#1')
        self.assertEqual(ack[9:11], b'!#')
        self.send(1, b'F', b'ALT.BIN')
        self.send(2, b'D', b'!@#!A!#!!&!?')
        self.send(3, b'Z')
        self.finish(4)
        self.assertEqual((self.root / 'ALT.BIN').read_bytes(), b'\x00\x81#!&\x7f')

    @unittest.skipUnless(shutil.which('kermit'), 'C-Kermit is not installed')
    def test_c_kermit_sender(self):
        self.stop()
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        slave_file = os.fdopen(slave, 'rb', buffering=0)
        self.addCleanup(slave_file.close)
        tty.setraw(slave)
        self.peer = subprocess.Popen([self.executable], cwd=self.root,
                                     stdin=master, stdout=master,
                                     stderr=subprocess.PIPE)
        source = self.root / 'source'
        source.mkdir()
        content = bytes(range(256)) * 20 + b'\x00' * 1024 + b'\r\n#&~'
        (source / 'SEND.BIN').write_bytes(content)
        sender = subprocess.Popen(
            ['kermit', '-Y', '-Q', '-C',
             f'set line {os.ttyname(slave)},set carrier-watch off,set flow none,'
             f'set file type binary,send {source / "SEND.BIN"} REAL.BIN,'
             'if fail exit 1,exit 0'],
            cwd=self.root, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE)
        try:
            _, errors = sender.communicate(timeout=30)
            self.assertEqual(sender.returncode, 0, errors.decode(errors='replace'))
            slave_file.close()
            self.assertEqual(self.peer.wait(timeout=25), 0, self.peer.stderr.read())
        finally:
            if sender.poll() is None:
                sender.kill()
                sender.wait()
        self.assertEqual((self.root / 'REAL.BIN').read_bytes(), content)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--cxx', default='c++')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='undos-krecv-') as build:
        executable = Path(build) / 'krecv-host'
        core = Path(build) / 'kermit.o'
        definitions = ['-DRECVONLY', '-DNO_LP', '-DNO_AT', '-DNO_SSW',
                       '-DNO_SCAN', '-DNO_CRC', '-DNODEBUG', '-DSTATIC=static',
                       '-DFN_MAX=256', '-DOBUFLEN=256']
        subprocess.run([args.cc, '-std=c11', *definitions, '-Dkermit=ek_kermit',
                        '-c', str(ROOT / 'userspace-apps/Krecv/ek18/kermit.c'),
                        '-o', str(core)], check=True)
        subprocess.run([args.cxx, '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        *definitions,
                        str(Path(__file__).with_name('krecv_host.cpp')),
                        str(ROOT / 'userspace-apps/Krecv/kermit.cpp'), str(core),
                        '-o', str(executable)],
                       check=True)
        ReceiveTests.executable = str(executable)
        unittest.main(argv=[__file__])
