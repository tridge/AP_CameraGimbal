"""Update-route and update-safety tests that run the original A8 loader and application.

Needs Unicorn 2 and A8_MCU_IMAGE. A missing image is an error, never a skip.
"""

import os
import random
import sys
import unittest

from unicorn.arm_const import UC_ARM_REG_PC

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import a8_loader_protocol as proto  # noqa: E402
from a8_loader_protocol import (  # noqa: E402
    BLOCK, FLASH_WINDOW_MAX, LoaderModel, Transfer, TransferError, build_frame, parse_reply,
    validate_image,
)
from a8_original import (  # noqa: E402
    APP, FLASH, PAGE, READY, READY_WORD, SAVED_HI, SAVED_LO, UART5_IRQ, USARTS,
    Loader, StockApplication, load_image, patch,
)

SAVED = slice(SAVED_LO - FLASH, SAVED_HI - FLASH)
READY_TAIL = slice(READY + 4 - FLASH, READY + PAGE - FLASH)
TAIL = random.Random(7).randbytes(PAGE - 4)


def board(ready=0xFFFFFFFF):
    """The captured board with a recognisable tail in the ready page."""
    return patch(load_image(), READY, ready.to_bytes(4, "little") + TAIL)


def make_image(size=0x1234, sp=0x20010000, seed=1):
    image = bytearray(random.Random(seed).randbytes(size))
    image[0:4] = sp.to_bytes(4, "little")
    image[4:8] = (APP + 0x401).to_bytes(4, "little")
    image[0x200:0x202] = proto.MARKER
    image[0x400:0x402] = b"\xfe\xe7"            # branch to self
    return bytes(image)


def started(flash, **kw):
    loader = Loader(flash, **kw)
    assert loader.start() == "loader", loader.faults
    return loader


def boot(flash):
    loader = Loader(flash)
    loader.start(10)
    return loader


class Route(unittest.TestCase):
    def test_loader_ignores_every_serial_port(self):
        begin = proto.begin_frame(0x1000)
        loader = started(board(), uart_bytes={name: begin * 20 for name in USARTS})
        self.assertEqual(set(loader.uart_taken.values()), {0})
        for name, base in USARTS.items():
            touched = [hex(a) for a in loader.touched if base <= a < base + 0x400]
            self.assertEqual(touched, [], f"loader used {name}")
        self.assertFalse(any(0x40020000 <= a < 0x40020800 for a in loader.touched), "DMA used")
        # Port clocks for PC12 (TX) and PD2 (RX), and the UART5 clock, stay off.
        self.assertEqual(loader.r32(0x40021018) & 0x30, 0)
        self.assertEqual(loader.r32(0x4002101C) & 1 << 20, 0)
        self.assertEqual([n for n in range(96) if loader.irq_enabled(n)], [19])
        # Even a forced UART5 interrupt only reaches an endless loop that reads nothing.
        handler = loader.r32(FLASH + 4 * (16 + UART5_IRQ)) & ~1
        forced = Loader(board(), uart_bytes={"UART5": begin})
        forced.run(handler, 1000)
        self.assertEqual((forced.uc.reg_read(UC_ARM_REG_PC), forced.uart_taken["UART5"]), (handler, 0))
        # Control: the same bytes over USB are answered at once.
        self.assertEqual(parse_reply(loader.exchange(begin), proto.CMD_BEGIN), proto.ST_OK)

    def test_stock_application_takes_the_update_request_only_from_usb(self):
        begin = proto.begin_frame(0x1000)
        app = StockApplication(board(READY_WORD))
        self.assertTrue(app.start(), app.faults)
        reached = []
        app.at(0x08021A4C, lambda: reached.append("camera command"))
        app.at(app.UPDATE_START, lambda: reached.append("update"))
        # Control: an ordinary camera command gets through the same UART5 path.
        app.uart5_receive(build_frame(0x0D, bytes(4), src=0x2C).replace(b"\xf0\x0d", b"\x6b\x0d"))
        self.assertEqual(reached, ["camera command"])
        for source in range(256):
            app.uart5_receive(build_frame(proto.CMD_BEGIN, (0x1000).to_bytes(4, "little"), src=source))
        self.assertEqual((reached, app.erased, app.resets), (["camera command"], [], 0))
        # Control: over USB the request clears the ready word and resets into the loader.
        app.usb_receive(begin)
        self.assertEqual((reached[-1], app.erased, app.resets), ("update", [READY], 1))
        self.assertEqual(app.flash()[READY_TAIL], TAIL)
        self.assertEqual(boot(app.flash()).state, "loader")


class StackPointer(unittest.TestCase):
    def test_bad_stack_pointer_bricks_and_is_rejected(self):
        bad = make_image(sp=0x20024000)
        flash = patch(board(READY_WORD), APP, bad)
        for _ in range(2):                       # every boot repeats the fault
            loader = boot(flash)
            self.assertIsNone(loader.state)
            self.assertTrue(loader.faults)
        self.assertFalse(validate_image(bad).ok)
        calls = []
        with self.assertRaises(TransferError):
            Transfer(bad, calls.append)
        self.assertEqual(calls, [])

    def test_limit(self):
        top = proto.SRAM_PROVEN_END - proto.LOADER_POP
        good = make_image(sp=top)
        self.assertTrue(validate_image(good).ok)
        loader = boot(patch(board(READY_WORD), APP, good))
        self.assertEqual((loader.state, loader.entry_msp), ("application", top + 16))
        for sp in (top + 8, top + 16, 0x20024000 - 16, top - 4, 0x20000000):
            self.assertFalse(validate_image(make_image(sp=sp)).ok, hex(sp))


class Bounds(unittest.TestCase):
    def test_loader_lets_an_overlong_transfer_erase_saved_pages(self):
        """The hazard itself, sent without the guard."""
        before = board()
        loader = started(before)
        loader.exchange(proto.begin_frame(0x1000))
        block = proto.MARKER + bytes(BLOCK - 2)
        for number in range((FLASH_WINDOW_MAX + PAGE) // BLOCK):
            loader.exchange(proto.data_frame(number, block))
        self.assertIn(SAVED_LO, loader.erased)
        self.assertNotEqual(loader.flash()[SAVED], before[SAVED])

    def test_guard_keeps_the_largest_image_inside_the_window(self):
        before, image = board(), make_image(FLASH_WINDOW_MAX)
        loader, sent = started(before), []
        transfer = Transfer(image, lambda f: sent.append(f) or loader.exchange(f))
        transfer.begin()
        while transfer.next_block < transfer.blocks:
            transfer.send_block()
        count = len(sent)
        with self.assertRaises(TransferError):
            transfer.send_block()
        self.assertEqual(len(sent), count)
        transfer.finish()
        after = loader.flash()
        self.assertEqual(after[:APP - FLASH], before[:APP - FLASH])
        self.assertEqual(after[APP - FLASH:SAVED.start], image)
        self.assertEqual(after[SAVED], before[SAVED])
        window = set(range(APP, SAVED_LO, PAGE)) | {READY}
        self.assertLessEqual(set(loader.erased) | loader.programmed, window)
        self.assertFalse(validate_image(make_image(FLASH_WINDOW_MAX + 1)).ok)

    def test_guard_refuses_early_finish(self):
        model, sent = LoaderModel(), []
        transfer = Transfer(make_image(), lambda f: sent.append(f[10]) or model.exchange(f))
        transfer.begin()
        transfer.send_block()
        with self.assertRaises(TransferError):
            transfer.finish()
        self.assertEqual(sent, [proto.CMD_BEGIN, proto.CMD_DATA])


class Install(unittest.TestCase):
    def check_installed(self, flash, before, image):
        self.assertEqual(flash[APP - FLASH:APP - FLASH + len(image)], image)
        self.assertEqual(flash[SAVED], before[SAVED])
        self.assertEqual(flash[:APP - FLASH], before[:APP - FLASH])
        self.assertEqual(boot(flash).state, "application")

    def test_ready_page_words_survive(self):
        before, image = board(), make_image()
        loader = started(before)
        Transfer(image, loader.exchange).run()
        self.assertEqual(loader.r32(READY), READY_WORD)
        self.assertEqual(loader.flash()[READY_TAIL], TAIL)
        self.check_installed(loader.flash(), before, image)

    def test_power_loss_at_each_stage_then_retry(self):
        before, image = board(), make_image()
        blocks = (len(image) + BLOCK - 1) // BLOCK
        for stop in (0, 1, 4, 15, 16, 17, blocks - 1, blocks, "ready page erased"):
            with self.subTest(stop=stop):
                loader = started(before)
                transfer = Transfer(image, loader.exchange)
                transfer.begin()
                while transfer.next_block < (blocks if isinstance(stop, str) else stop):
                    transfer.send_block()
                if isinstance(stop, str):
                    loader.cut_after_erase = READY
                    with self.assertRaises(TransferError):
                        transfer.finish()
                    self.assertEqual(loader.r32(READY), 0xFFFFFFFF)
                cut = loader.flash()
                self.assertEqual(cut[SAVED], before[SAVED])
                retry = started(cut)             # cold boot stays in the loader
                Transfer(image, retry.exchange).run()
                self.check_installed(retry.flash(), before, image)

    def test_lost_replies(self):
        before, image = board(), make_image()
        loader, seen = started(before), set()

        def lossy(frame):
            reply = loader.exchange(frame)
            if frame in seen:
                return reply
            seen.add(frame)
            return b""
        Transfer(image, lossy).run()
        self.check_installed(loader.flash(), before, image)

    def test_silent_loader_ends_the_transfer(self):
        sent = []
        with self.assertRaises(TransferError):
            Transfer(make_image(), lambda f: sent.append(f) or b"").run()
        self.assertEqual(len(sent), Transfer.ATTEMPTS)

    def test_corruption_on_the_link_is_not_committed(self):
        loader, image = started(board()), make_image()

        def corrupt(frame):
            if frame[10] == proto.CMD_DATA and frame[11] == 9:
                frame = frame[:20] + bytes([frame[20] ^ 1]) + frame[21:]
            return loader.exchange(frame)
        with self.assertRaisesRegex(TransferError, "0xf9"):
            Transfer(image, corrupt).run()
        self.assertEqual(boot(loader.flash()).state, "loader")


class Model(unittest.TestCase):
    def test_model_answers_like_the_original(self):
        for seed in range(6):
            rng, image = random.Random(seed), make_image(0x900 + 77 * seed, seed=seed)
            loader, model = started(board()), LoaderModel()
            blocks = (len(image) + BLOCK - 1) // BLOCK
            frames = [proto.data_frame(0, image[:BLOCK]), proto.finish_frame(1, 1)]
            frames += [proto.begin_frame(s) for s in (0, 0x203, FLASH_WINDOW_MAX + 1, len(image))]
            for number in range(blocks):
                frame = proto.data_frame(number, image[number * BLOCK:(number + 1) * BLOCK])
                if number == 4:
                    frames.append(proto.data_frame(4, bytes(BLOCK)))
                frames += [frame] * rng.choice((1, 1, 2))
                if rng.random() < 0.2:
                    frames.append(proto.data_frame(number + 5, bytes(BLOCK)))
            total = proto.byte_sum(image)
            frames += [proto.finish_frame(len(image) - 1, total),
                       proto.finish_frame(len(image), total + 1),
                       proto.finish_frame(len(image), total), proto.finish_frame(len(image), total)]
            for index, frame in enumerate(frames):
                expected = parse_reply(loader.exchange(frame), frame[10])
                self.assertEqual(parse_reply(model.exchange(frame), frame[10]), expected,
                                 f"seed {seed} frame {index} {frame[:16].hex()}")
            self.assertEqual(loader.r32(READY) == READY_WORD, model.ready_word_written)
            self.assertTrue(model.ready_word_written)


if __name__ == "__main__":
    unittest.main()
