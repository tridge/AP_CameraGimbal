#!/usr/bin/env python3
"""Host-side A8 gimbal-MCU updater — SIMULATION ONLY.

It speaks the recovered factory-loader "pc link" protocol, validates an image
fully before the first write (marker, size, link address, vector table), and
runs the transfer against an in-process LoaderModel (or, with --renode, the
Renode fixture under firmware/renode). There is NO serial or USB transport in
this version: --transport is fixed to "null" and a real port cannot be opened.

Exit status: 0 only if the simulated install committed and a cold boot would
reach the application. Any validation failure, loader rejection, or simulated
disconnect returns nonzero.
"""

from __future__ import annotations
import argparse
import sys

from a8_loader_protocol import (
    LoaderModel, NullTransport, Transfer, TransferError,
)


class Disconnect(Exception):
    """A simulated USB/serial drop at a chosen stage."""


def run_update(image: bytes, loader: LoaderModel, *, drop_at=None, drop_block=None,
               log=print):
    """Drive begin/data/finish against the loader model.

    drop_at in {"begin","data","finish"} simulates a disconnect at that stage;
    for "data", drop_block is the 0-based block after which the link dies.
    Returns (ok, detail).
    """
    try:
        transfer = Transfer(image, loader.exchange)
    except TransferError as error:
        log(f"  {error}")
        return False, "image rejected before any write"
    if drop_at == "begin":
        raise Disconnect("link lost during begin (no flash change committed)")
    try:
        transfer.begin()
        while transfer.next_block < transfer.blocks:
            transfer.send_block()
            if drop_at == "data" and transfer.next_block - 1 == (drop_block or 0):
                raise Disconnect(f"link lost after data block {transfer.next_block - 1}")
        if drop_at == "finish":
            raise Disconnect("link lost before finish (ready word not written)")
        transfer.finish()
    except TransferError as error:
        return False, str(error)
    return True, "committed"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("image", help="MCU application image to install")
    ap.add_argument("--transport", default="null", choices=["null"],
                    help="only 'null' exists; there is no real serial/USB here")
    ap.add_argument("--renode", action="store_true",
                    help="(placeholder) use firmware/renode fixture if present")
    ap.add_argument("--drop-at", choices=["begin", "data", "finish"])
    ap.add_argument("--drop-block", type=int)
    args = ap.parse_args(argv)

    print("A8 gimbal-MCU updater — SIMULATION ONLY. No device is touched.")
    print(f"transport: {NullTransport.name}")
    try:
        NullTransport().send(b"")
    except Exception as exc:  # expected: proves there is no real transport
        print(f"(confirmed no hardware path: {exc})")

    with open(args.image, "rb") as fh:
        image = fh.read()

    loader = LoaderModel()
    try:
        ok, detail = run_update(image, loader, drop_at=args.drop_at,
                                drop_block=args.drop_block)
    except Disconnect as d:
        print(f"  DISCONNECT: {d}")
        print(f"  recovery: cold boot would land in {loader.committed()}")
        return 2

    print(f"  result: {detail}; cold boot -> {loader.committed()}")
    return 0 if ok and loader.committed() == "application" else 1


if __name__ == "__main__":
    sys.exit(main())
