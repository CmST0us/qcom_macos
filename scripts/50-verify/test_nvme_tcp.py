"""Verify partial TCP replies, peer selection and the final UEFI commit handshake."""
from contextlib import nullcontext
from dataclasses import replace
import hashlib
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import MagicMock, Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from storage_geometry import ufs_layout_from_probe  # noqa: E402
from storage_plan import CHECK, ENTRY, HEADER, Plan, Record, WRITE, ZERO  # noqa: E402
import storage_tcp as tcp  # noqa: E402

ID = bytes(range(32))
SN530 = f"512:1000215216:{ID.hex()}"


def msg(kind, index):
    return tcp.MESSAGE.pack(ord(kind), index)


class Peer:
    def __init__(self, replies):
        self.remaining = bytearray(replies)
        self.received = []

    def recv(self, size):
        data = self.remaining[:min(size, 3)]
        del self.remaining[:len(data)]
        return bytes(data)

    def sendall(self, data):
        self.received.append(data)


class TransportTests(unittest.TestCase):
    def setUp(self):
        data = b"disk" * 1024
        records = tuple(Record(n * 8, len(data), action, hashlib.sha256(data).digest(), data)
                        for n, action in enumerate((CHECK, WRITE, ZERO, WRITE)))
        manifest = HEADER.pack(b"Q8BNVI01", 2, 4, 1, 512, 1000215216, ID)
        manifest += b"".join(ENTRY.pack(r.lba, r.size, r.op, r.digest) for r in records)
        self.plan = Plan(manifest, 1, records, {})
        self.digest = hashlib.sha256(manifest).digest()
        self.prefix = msg("H", 1) + ID + self.digest
        self.records = msg("S", 0) + msg("D", 1) + msg("V", 1) + msg("V", 2) + msg("S", 3)
        self.done = msg("R", 4) + msg("F", 4) + tcp.TOTAL.pack(8192)
        self.reply = self.prefix + self.records + self.done

    def test_geometry_is_supplied_by_the_local_probe(self):
        for size, count in ((512, 1_000_215_216), (4096, 125_026_902)):
            layout, identity = tcp.target("192.0.2.15", f"{size}:{count}:{ID.hex()}")
            self.assertEqual(layout.data_bytes, 493_929_627_648)
            self.assertEqual(identity, ID)
        for disk in ("", SN530 + " ", SN530[:-1], f"512:1:{ID.hex()}",
                     f"4096:9999999999:{ID.hex()}", "512:1000215216:" + "0" * 64):
            with self.assertRaises(ValueError):
                tcp.target("192.0.2.15", disk)
        for ip in ("localhost", "::1", "0.0.0.0", "0.0.0.1", "127.0.0.1", "255.255.255.255", "224.0.0.1"):
            with self.assertRaises(ValueError):
                tcp.target(ip, SN530)
            with self.assertRaises(ValueError):
                tcp.target("192.0.2.15", SN530, ip)
        with self.assertRaises(ValueError):
            tcp.target("192.0.2.15", SN530, "192.0.2.15")

    def test_storage_probe_uses_explicit_medium_and_native_geometry(self):
        address = "192.0.2.15"
        count = 31_246_349
        disk = f"4096:{count}:{ID.hex().upper()}"
        ufs = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=4096, total_blocks=count)
        self.assertEqual(tcp.storage_target("ufs", address, disk), (ufs, ID))
        self.assertEqual(tcp.storage_target("nvme", address, disk), tcp.target(address, disk))
        self.assertEqual(tcp.storage_target("nvme", address, SN530), tcp.target(address, SN530))
        for storage, token in (("auto", disk), ("", disk), (None, disk), ("ufs", SN530),
                               ("ufs", f"4096:{(1 << 32) + 1}:{ID.hex()}"), ("ufs", disk + " "),
                               ("nvme", None), ("nvme", disk[:-1]), ("ufs", f"4096:{count}:" + "0" * 64)):
            with self.subTest(storage=storage, disk=token), self.assertRaises(ValueError):
                tcp.storage_target(storage, address, token)
        for peer in (address, "127.0.0.1", "::1"):
            with self.assertRaises(ValueError):
                tcp.storage_target("ufs", address, disk, peer_ip=peer)

    def storage_plan(self, medium, mode, *, reuse_system=False):
        header = struct.pack("<8sIIIIQII32s", b"Q8BINS02", mode, 4, 1, 4096, 31_246_349, medium, 3, ID)
        records = self.plan.records
        if mode == 1 and not reuse_system:
            records = (replace(records[0], op=WRITE), *records[1:])
        body = b"".join(ENTRY.pack(r.lba, r.size, r.op, r.digest) for r in records)
        return Plan(header + body, 1, records, {})

    def test_edl_only_install_is_rejected_before_routing_or_handshake(self):
        plan = self.storage_plan(1, 1, reuse_system=True)
        with patch.object(tcp.socket, "socket", side_effect=AssertionError("network")), \
                self.assertRaisesRegex(ValueError, "EDL"):
            tcp.transfer("192.0.2.5", plan, lambda _: None)
        peer = Peer(b"")
        with self.assertRaisesRegex(ValueError, "EDL"):
            tcp.transmit(peer, plan, lambda _: None)
        self.assertEqual(peer.received, [])

    def test_v2_command_and_h1_handshake_use_full_manifest_and_selected_medium(self):
        self.assertEqual(tcp.PORT, 54572)
        route = Mock()
        route.getsockname.return_value = ("192.0.2.3", 1025)
        for medium, storage in ((1, "ufs"), (2, "nvme")):
            for mode, action in ((1, "install"), (2, "update"), (3, "repair")):
                plan = self.storage_plan(medium, mode)
                digest = hashlib.sha256(plan.manifest).digest()
                peer = Peer(msg("H", 1) + ID + digest + self.records + self.done)
                connection = Mock(recv=peer.recv, sendall=peer.sendall)
                messages = []
                with self.subTest(storage=storage, action=action), \
                        patch.object(tcp.socket, "socket", return_value=nullcontext(route)), \
                        patch.object(tcp, "_connect", return_value=nullcontext(connection)) as connect:
                    result = tcp.transfer("192.0.2.5", plan, messages.append, peer_ip="192.0.2.243")
                    connect.assert_called_once_with("192.0.2.5", "192.0.2.3")
                    self.assertIn(f"qcom_macos-installer.efi {storage} {action} 192.0.2.5 192.0.2.243 {digest.hex()}", messages)
                    self.assertEqual(peer.received, [tcp.LENGTH.pack(len(plan.manifest)) + plan.manifest,
                                                     plan.payload(1), digest])
                    self.assertFalse(peer.remaining)
                    self.assertEqual((result["written"], result["matched"], result["sent"]), (8192, 8192, 4096))

    def test_v2_rejects_h2_and_legacy_fingerprint_offset_before_sending(self):
        plan = self.storage_plan(1, 3)
        digest = hashlib.sha256(plan.manifest).digest()
        for greeting in (msg("H", 2) + ID, msg("H", 1) + HEADER.unpack_from(plan.manifest)[-1]):
            peer = Peer(greeting + digest)
            with self.assertRaises(ValueError):
                tcp.transmit(peer, plan, lambda _: None)
            self.assertEqual(peer.received, [])

    def test_source_translation_keeps_the_route_and_binds_the_console_to_the_seen_peer(self):
        route = Mock()
        route.getsockname.return_value = ("192.0.2.3", 1025)
        sender = Peer(self.reply)
        connection = Mock(recv=sender.recv, sendall=sender.sendall)
        messages = []
        with patch.object(tcp.socket, "socket", return_value=nullcontext(route)), \
                patch.object(tcp, "_connect", return_value=nullcontext(connection)) as connect:
            def ready():
                self.assertTrue(messages[-1].startswith("Q8BNvmeInstall.efi update "))
                connect.assert_not_called()
                messages.append("listener ready")

            tcp.transfer("192.0.2.5", self.plan, messages.append, peer_ip="192.0.2.243", ready=ready)
        self.assertIn("listener ready", messages)
        connect.assert_called_once_with("192.0.2.5", "192.0.2.3")
        self.assertIn(f"Q8BNvmeInstall.efi update 192.0.2.5 192.0.2.243 {self.digest.hex()}", messages)

    def test_partial_reads_skip_written_zero_and_buffered_records(self):
        peer = Peer(self.reply)
        result = tcp.transmit(peer, self.plan, lambda _: None)
        self.assertEqual(peer.received, [tcp.LENGTH.pack(len(self.plan.manifest)) + self.plan.manifest,
                                         self.plan.payload(1), self.digest])
        self.assertFalse(peer.remaining)
        self.assertEqual((result["written"], result["matched"], result["sent"]), (8192, 8192, 4096))

    def test_wait_for_board_greeting_even_if_early_connections_close(self):
        closed, reset, accepted = MagicMock(), MagicMock(), MagicMock()
        closed.recv.return_value = b""
        reset.recv.side_effect = ConnectionResetError()
        accepted.recv.return_value = b"H"
        attempts = [ConnectionRefusedError(), closed, reset, accepted]
        with patch.object(tcp.socket, "create_connection", side_effect=attempts), patch.object(tcp.time, "sleep"):
            with tcp._connect("192.0.2.5", "192.0.2.3") as connection:
                self.assertIs(connection, accepted)
                accepted.__exit__.assert_not_called()
        accepted.recv.assert_called_once_with(1, tcp.socket.MSG_PEEK)
        for sock in (closed, reset, accepted):
            sock.__exit__.assert_called_once()
            sock.sendall.assert_not_called()

    def test_received_handshake_is_not_retried_on_disconnect(self):
        route = Mock()
        route.getsockname.return_value = ("192.0.2.3", 1025)
        peer = Peer(self.prefix)
        connection = Mock(recv=peer.recv, sendall=peer.sendall)
        with patch.object(tcp.socket, "socket", return_value=nullcontext(route)), \
                patch.object(tcp, "_connect", return_value=nullcontext(connection)) as connect:
            with self.assertRaises(ConnectionError):
                tcp.transfer("192.0.2.5", self.plan, lambda _: None)
        connect.assert_called_once()
        self.assertEqual(len(peer.received), 1)

    def test_wrong_identity_or_local_approval_sends_nothing(self):
        for index in (0, 4, 8, len(self.prefix) - 1):
            peer = Peer(self.reply)
            peer.remaining[index] ^= 1
            with self.assertRaises(ValueError):
                tcp.transmit(peer, self.plan, lambda _: None)
            self.assertEqual(peer.received, [])

    def test_disallow_out_of_sequence_and_unrequested_payloads(self):
        for responses in (msg("D", 0), msg("S", 1), msg("F", 4), msg("S", 0) + msg("V", 1),
                          msg("S", 0) + msg("S", 1) + msg("D", 2), self.records + msg("R", 3)):
            peer = Peer(self.prefix + responses)
            with self.assertRaises(ValueError):
                tcp.transmit(peer, self.plan, lambda _: None)
            expected = [self.plan.payload(1)] if responses.startswith(self.records) else []
            self.assertEqual(peer.received[1:], expected)

    def test_input_replaced_at_confirmation_stops_efi_commit(self):
        peer = Peer(self.reply)
        with patch.object(Plan, "check_inputs", side_effect=(None, None, ValueError("changed"))):
            with self.assertRaisesRegex(ValueError, "changed"):
                tcp.transmit(peer, self.plan, lambda _: None)
        self.assertNotIn(self.digest, peer.received)

    def test_disconnect_or_incorrect_final_accounting_is_not_success(self):
        for length in (0, 8, len(self.prefix), len(self.reply) - 24, len(self.reply) - 16, len(self.reply) - 1):
            with self.assertRaises(ConnectionError):
                tcp.transmit(Peer(self.reply[:length]), self.plan, lambda _: None)
        with self.assertRaises(ValueError):
            tcp.transmit(Peer(self.reply[:-8] + bytes(8)), self.plan, lambda _: None)


if __name__ == "__main__":
    unittest.main()
