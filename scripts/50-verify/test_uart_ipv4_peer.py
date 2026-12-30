"""Exercise the console's optional network path without a real serial port."""
from contextlib import redirect_stdout
import errno
import io
from pathlib import Path
import socket
import struct
import unittest
from unittest.mock import Mock, patch
import zlib

from test_trial_uart_console import TAG, frame, live, monitor, row
import uart_ipv4_peer as net


ARP = bytes.fromhex("ffffffffffff0200000000010806") + bytes(range(28))


def ethernet(data):
    return f"NET {len(data)} {zlib.crc32(data):08x} ".encode() + data.hex().encode()


class SerialNetworkTests(unittest.TestCase):
    def setUp(self):
        peer, self.host = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.addCleanup(peer.close)
        self.addCleanup(self.host.close)
        self.host.settimeout(1)
        self.link = net.SerialNetwork(peer)

    def test_bounds_checksum_and_no_raw_payload_in_summary(self):
        for data in (ARP[:14], ARP.ljust(1514, b"x")):
            self.link.from_guest(ethernet(data))
            self.assertEqual(self.host.recv(1600), data)
        bad = ethernet(ARP)
        for record in (bad[:-1], bad[:-2] + b"ff", bad + b"0", ethernet(ARP[:13]), ethernet(bytes(1515))):
            self.link.from_guest(record)
        self.assertEqual(self.link.summary(), "NETSTAT up=0 invalid=5 tx_arp=2")
        peer = Mock()
        peer.send.side_effect = OSError(errno.ENOBUFS, "full")
        blocked = net.SerialNetwork(peer)
        blocked.from_guest(bad)
        self.assertEqual(blocked.stats["host_drops"], 1)

    def test_backpressure_reset_and_reconnect(self):
        self.assertEqual(self.link.request(0), bytes((4, 1)))
        self.assertIsNone(self.link.request(1))
        self.link.acknowledge(False, 1)
        self.assertIsNone(self.link.request(2))
        self.assertEqual(self.link.request(3), bytes((4, 1)))
        self.link.acknowledge(True, 3)
        for _ in range(35):
            self.host.send(ARP)
            self.link.from_host()
        self.assertEqual(len(self.link.queue), 32)
        self.assertEqual(self.link.stats["guest_drops"], 3)
        self.assertEqual(self.link.request(4), struct.pack("<BBHI", 4, 2, len(ARP), zlib.crc32(ARP)))
        self.link.reset()
        self.assertFalse(self.link.queue)
        self.assertEqual(self.link.request(5), bytes((4, 1)))

    def test_write_splits_frame_and_handles_short_writes(self):
        sent = bytearray()

        def write(fd, data):
            self.assertLessEqual(len(data), 32)
            sent.extend(data[:13])
            return min(len(data), 13)

        with patch.object(net.select, "select", return_value=([], [3], [])), \
             patch.object(net.time, "sleep"), patch.object(net.os, "write", side_effect=write):
            self.assertTrue(net.write_payload(3, ARP))
            self.assertEqual(sent, ARP.hex().encode())
        with patch.object(net.select, "select", return_value=([], [], [])):
            self.assertFalse(net.write_payload(3, ARP))

    def test_network_interleaves_with_preview_and_never_records_frames(self):
        console = object()
        stdin = Mock()
        port = Mock()
        port.path.relpath.return_value = "frame.png"
        trace = io.BytesIO()
        log = Mock()
        log.__enter__ = Mock(return_value=trace)
        log.__exit__ = Mock(return_value=False)
        packet = row(ethernet(ARP).decode())
        self.host.send(ARP)
        events = iter([live(0), row("ACK 1 OK") + packet[:20], packet[20:], self.link.peer,
                       row("READY 1"), row("READY 2"), row("READY 2"), "small\n",
                       row("ACK 2 OK"), frame(3), row("ACK 3 OK"), b""])

        def select_ready(*args):
            event = next(events)
            if event is self.link.peer:
                return [event], [], []
            if isinstance(event, str):
                stdin.buffer = io.BytesIO(event.encode())
                return [stdin], [], []
            port.read.return_value = event
            return [console], [], []

        port.write.side_effect = lambda fd, packet: len(packet)
        writes = []
        with (patch.dict(monitor.__globals__, os=port, sys=Mock(stdin=stdin),
                         select=Mock(select=select_ready)),
              patch.object(net, "write_payload", side_effect=lambda fd, data: not writes.append(data)),
              patch.object(Path, "open", return_value=log), patch.object(Path, "write_bytes"),
              patch.object(Path, "read_bytes", return_value=b"png"), redirect_stdout(io.StringIO())):
            monitor(console, TAG, Path("fixture"), self.link)
        self.assertEqual(self.host.recv(1514), ARP)
        self.assertEqual(writes, [ARP])
        self.assertEqual(self.link.stats, {"rx_arp": 1, "tx_arp": 1})
        calls = [struct.unpack_from("<IBB", call.args[1], 12) for call in port.write.call_args_list]
        self.assertEqual(calls, [(1, 4, 1), (2, 4, 2), (3, 3, 6)])
        self.assertNotIn(ARP.hex().encode(), trace.getvalue())
        self.assertIn(row("ACK 3 OK").rstrip(), trace.getvalue())

    def test_dhcp_labels_require_well_formed_options(self):
        header = bytearray(240)
        header[-4:] = bytes.fromhex("63825363")
        self.assertEqual(net.dhcp_class(header + bytes([0, 53, 1, 5, 255])), "dhcp_ack")
        self.assertEqual(net.dhcp_class(header + bytes([53, 2, 5])), "dhcp")
        self.assertEqual(net.dhcp_class(header[:30]), "bootp")

    def test_one_keyboard_request_has_a_short_deadline_behind_network_traffic(self):
        for delay in (0.5, 1.1):
            with self.subTest(delay=delay):
                self.link.reset()
                console, stdin, port = object(), Mock(), Mock()
                stdin.buffer = io.BytesIO(b"key enter\nkey down\n")
                clock = 0
                events = iter([live(0), stdin, row("ACK 1 OK"), row("ACK 2 OK"), b""])

                def select_ready(*args):
                    nonlocal clock
                    event = next(events)
                    if event is stdin:
                        return [stdin], [], []
                    if event == row("ACK 1 OK"):
                        clock += delay
                    port.read.return_value = event
                    return [console], [], []

                port.write.side_effect = lambda fd, packet: len(packet)
                with (patch.dict(monitor.__globals__, os=port, sys=Mock(stdin=stdin),
                                 time=Mock(monotonic=lambda: clock), select=Mock(select=select_ready)),
                      patch.object(Path, "open", return_value=io.BytesIO()), redirect_stdout(io.StringIO())):
                    monitor(console, TAG, Path("fixture"), self.link)
                requests = [call.args[1][16:19] for call in port.write.call_args_list]
                expected = [bytes((4, 1, 0))]
                if delay < 1:
                    expected.append(bytes((1, 0, 40)))
                self.assertEqual(requests, expected)


if __name__ == "__main__":
    unittest.main()
