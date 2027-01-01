"""Gate for the A8 USB install tool. Runs every case in its own process, in parallel.

Exit status 1 means a test failed. Exit status 2 means everything that could run passed, and
something was not run. It never returns 0 while BLOCKED has an entry.
"""
from concurrent.futures import ThreadPoolExecutor
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
MODULES = ("test_a8_update", "test_a8_review", "test_a8_guard")
UPDATE, PROTOCOL = "a8_update.py", "a8_loader_protocol.py"

# Each edit removes one safety rule. The named test must then fail.
MUTATIONS = (
    (PROTOCOL, "sp + LOADER_POP > SRAM_PROVEN_END", "False", "Packages.test_stack_pointer"),
    (PROTOCOL, "self.next_block >= self.blocks or APP_LINK_ADDR + offset + BLOCK > SAVED_PAGES",
     "False", "Packages.test_session_never_sends_past_the_image"),
    (PROTOCOL, "image[MARKER_OFFSET:MARKER_OFFSET + 2] != MARKER", "False", "Packages.test_marker"),
    (UPDATE, 'if hashlib.sha256(image).hexdigest() != manifest["sha256"]:', "if False:",
     "Packages.test_hash"),
    (UPDATE, 'if len(image) != manifest["size"]:', "if False:", "Packages.test_size"),
    (UPDATE, 'if manifest["link_address"].lower() != f"0x{proto.APP_LINK_ADDR:08x}":', "if False:",
     "Packages.test_link_address"),
    (UPDATE, "if BLOCK.unpack_from(image, offset) != expected:", "if False:",
     "Packages.test_identity_block"),
    (UPDATE, 'if kind != "release" and kind not in allowed:', "if False:",
     "Packages.test_special_kinds_need_their_own_flag"),
    (UPDATE, 'if (manifest["product"], manifest["mcu"]) != ("SIYI A8 mini", "N32G4FR"):',
     "if False:", "Packages.test_manifest"),
    (UPDATE, "if not vectors[index] & 1 or not 0x40 <= offset <= len(image) - 2:", "if False:",
     "Packages.test_vectors"),
    (UPDATE, "known = STOCK_IMAGES.get(hashlib.sha256(image).hexdigest())",
     'known = ("0.4.9", 0)', "Packages.test_stock_images"),
    (UPDATE, "if not args.stock:", "if False:", "Consent.test_install_needs_a_valid_stock_image"),
    (UPDATE, "if answer != description:", "if False:", "Consent.test_wrong_or_missing_confirmation"),
    (UPDATE, "    if motors is not False:\n        ui.confirm_motors(", "    if False:\n        ui.confirm_motors(",
     "Consent.test_running_motors_need_their_own_consent"),
    (UPDATE, "if not args.write:", "if False:", "ReadOnly.test_dry_run_changes_nothing"),
    (UPDATE, "if len(found) > 1:", "if False:", "Selection.test_two_units_are_refused"),
    (UPDATE, "if self.location not in (None, port.location):", "if False:",
     "Selection.test_unit_in_another_socket_is_refused"),
    (UPDATE, "if info and info.unit_id and self.unit_id and info.unit_id != self.unit_id:",
     "if False:", "Selection.test_exchanged_unit_is_noticed"),
    (UPDATE, " and port.product.startswith(USB_PRODUCT)", "",
     "Selection.test_other_devices_with_the_same_usb_id_are_never_opened"),
    (UPDATE, "if codes != {PRODUCT_CODE}:", "if False:", "Selection.test_wrong_board_is_refused"),
    (UPDATE, "if loader != LOADER_VERSION:", "if False:", "Selection.test_unknown_loader_is_refused"),
    (UPDATE, "if base not in firmware.bases:", "if False:",
     "Selection.test_unsupported_starting_version_is_refused"),
    # Session.begin() and what it relies on
    (UPDATE, "if self.started is None or self.started is not self.link:", "if False:",
     "Guard.test_hidden_finished_image_is_not_overwritten"),
    (UPDATE, "if self.started is None or self.started is not self.link:", "if self.started is None:",
     "Guard.test_each_proof_is_needed"),
    (UPDATE, "if self.link.session_open() is not False:", "if False:", "Guard.test_each_proof_is_needed"),
    (UPDATE, "if self.link.session_open() is not False:", "if self.link.session_open():",
     "Guard.test_each_proof_is_needed"),
    (UPDATE, "if not self.proved:", "if False:", "Guard.test_blocks_need_the_begin_of_the_same_session"),
    (UPDATE, "for replies in (answers[0], answers[2], answers[4]):", "for replies in ():",
     "Guard.test_no_answer_is_no_proof"),
    (UPDATE, 'if info.mode == "loader" and marked:', 'if info.mode == "loader":',
     "Guard.test_lost_mark_proves_no_restart"),
    (UPDATE, "    info = updater.recheck(info)\n", "", "Guard.test_changed_unit_after_the_question"),
    (UPDATE, "if transfers == self.TRANSFERS:", "if transfers == 9:",
     "PowerCut.test_connection_that_always_drops_ends"),
    (UPDATE, " and reply[1:1 + len(number)] == number", "",
     "LineFaults.test_late_reply_does_not_answer_the_next_block"),
    (UPDATE, 'FLUSH = (b"\\xaa" + bytes(15)) * 10', "FLUSH = bytes(280)",
     "LoaderFacts.test_zeros_block_the_receiver_and_the_flush_does_not"),
    (UPDATE, "if (info.mode, info.version) != (wanted, firmware.version):", "if False:",
     "Confirmation.test_old_version_still_running"),
    (UPDATE, "if health not in (HEALTH_PENDING, HEALTH_OK, HEALTH_UNPROVEN) or faults:", "if False:",
     "Confirmation.test_reported_fault"),
    (UPDATE, "if (kind, motors, word, build) !=", "if () and () !=", "Confirmation.test_wrong_build"),
    (UPDATE, "HEALTH_PENDING, HEALTH_OK = 0, 1\nHEALTH_UNPROVEN = 2", "HEALTH_PENDING, HEALTH_OK = 0, 2\nHEALTH_UNPROVEN = 1",
     "Confirmation.test_usb_proof_is_never_recorded"),
    (UPDATE, "if good == 3:", "if good == 1:", "Confirmation.test_firmware_that_keeps_restarting"),
    (UPDATE, "text = text.replace(secret, \"[not recorded]\")", "pass",
     "Output.test_log_leaves_out_the_unit_id"),
)

# Edits around the guard. Whatever they break, no block may reach a ready image, because
# Session.begin() stands between all of this code and the first block.
AROUND = (
    ("    info = updater.recheck(info)\n", ""),
    ("            if self.link.session_open() is False:\n                self.started", "            if True:\n                self.started"),
    ("            except (LinkLost, NoReply):\n                self.started = None\n", "            except (LinkLost, NoReply):\n"),
    ("                restarts += 1\n                self.started = None\n", "                restarts += 1\n"),
    ("        self.started, marked = None, False\n", "        marked = False\n"),
    ("            if session.finish_sent:\n", "            if False:\n"),
    ("if transfers == self.TRANSFERS:", "if transfers == 9:"),
    ("if info and info.unit_id and self.unit_id and info.unit_id != self.unit_id:", "if False:"),
    ("if self.location not in (None, port.location):", "if False:"),
    (" and reply[1:1 + len(number)] == number", ""),
)
UNGUARDED = ((("if self.started is None or self.started is not self.link:", "if False:"),
              ("if self.link.session_open() is not False:", "if False:")))
FAULTS = "test_a8_guard.Faults.test_random_faults"
HAZARD, CLEAN = "block sent while the ready word is set", "no block over a ready image"

BLOCKED = (
    "a8_usb_serial.py: run on Linux pseudo-terminals only, by gimbal-mcu-bench-test. Never on USB or macOS",
    "USB on a real unit: port names, product text, restart, and reconnection after each reset",
    "the replacement firmware: a stand-in answers here. gimbal-mcu-bench-test uses the built image",
    "real flash timing, power loss during an erase, and whether USB alone keeps the MCU powered",
)


def run(name, tools=TOOLS):
    result = subprocess.run([sys.executable, "-B", "-m", "unittest", name], cwd=tools,
                            capture_output=True, text=True, timeout=300)
    complete = "\nRan 0 tests" not in result.stderr and "skipped" not in result.stderr
    return result.returncode == 0 and complete, result.stderr + result.stdout


def mutated(mutation):
    file, old, new, test = mutation
    with tempfile.TemporaryDirectory() as directory:
        tools = Path(directory) / "tools"
        shutil.copytree(TOOLS, tools, ignore=shutil.ignore_patterns("__pycache__"))
        source = tools / file
        text = source.read_text()
        if text.count(old) != 1:
            return False, f"mutation no longer applies: {old}"
        source.write_text(text.replace(old, new))
        module = "test_a8_guard" if test.startswith("Guard.") else "test_a8_update"
        passed, output = run(f"{module}.{test}", tools)
        caught = not passed and "FAILED (" in output
        return caught, output if not caught else ""


def around(edits, hazard):
    """Random faults on an edited tool. hazard: whether they must find a second transfer."""
    with tempfile.TemporaryDirectory() as directory:
        tools = Path(directory) / "tools"
        shutil.copytree(TOOLS, tools, ignore=shutil.ignore_patterns("__pycache__"))
        text = (tools / UPDATE).read_text()
        for old, new in edits:
            if text.count(old) != 1:
                return False, f"mutation no longer applies: {old}"
            text = text.replace(old, new)
        (tools / UPDATE).write_text(text)
        output = run(FAULTS, tools)[1]
    return (HAZARD in output) == hazard and (CLEAN in output) != hazard, output


def main():
    image = os.environ.get("A8_MCU_IMAGE", "")
    vendor = os.environ.get("A8_MCU_IMAGE_0412") or os.path.join(
        os.path.dirname(image), "..", "vendor", "gimbal-v0.4.12-svn10733.bin")
    missing = [text for text, absent in (
        ("A8_MCU_IMAGE: the captured 512 KiB controller image", not os.path.isfile(image)),
        ("A8_MCU_IMAGE_0412: the stock 0.4.12 gimbal image", not os.path.isfile(vendor)),
        ("Unicorn 2 in this Python", importlib.util.find_spec("unicorn") is None)) if absent]
    if missing:
        print("gimbal-mcu-updater-test: BLOCKED, nothing was run. Missing:")
        for text in missing:
            print("  " + text)
        return 2
    os.environ["A8_MCU_IMAGE"] = os.path.abspath(image)
    os.environ["A8_MCU_IMAGE_0412"] = os.path.abspath(vendor)
    sys.path.insert(0, str(TOOLS))
    suite = unittest.defaultTestLoader.loadTestsFromNames(MODULES)
    names = [test.id() for module in suite for group in module for test in group]
    names = list(dict.fromkeys(names))
    with ThreadPoolExecutor(int(os.environ.get("A8_JOBS", os.cpu_count() or 1))) as pool:
        jobs = [(name, pool.submit(run, name)) for name in names]
        jobs += [(f"rule removed, {m[3]} fails: {m[1].strip()[:60]}", pool.submit(mutated, m))
                 for m in MUTATIONS]
        jobs += [(f"edited, no second transfer: {edit[0].strip()[:60]!r}", pool.submit(around, (edit,), False))
                 for edit in AROUND]
        jobs.append(("without the guard the same faults do reach a second transfer",
                     pool.submit(around, UNGUARDED, True)))
        results = [(name, *job.result()) for name, job in jobs]
    failed = 0
    for name, passed, output in results:
        print("PASS" if passed else "FAIL", name)
        if not passed:
            failed += 1
            print(output)
    print(f"{len(results) - failed} of {len(results)} checks passed")
    if failed:
        return 1
    print("gimbal-mcu-updater-test: BLOCKED. Not run:")
    for reason in BLOCKED:
        print("  " + reason)
    return 2


if __name__ == "__main__":
    sys.exit(main())
