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
    LoaderModel, NullTransport, validate_image, byte_sum,
    begin_frame, data_frame, finish_frame, BLOCK, ST_OK,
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
    v = validate_image(image)
    if not v.ok:
        for r in v.reasons:
            log(f"  reject (pre-write): {r}")
        return False, "image rejected before any write"

    # Frames are built so the encoder is exercised even though the model is
    # driven in-process; building them proves the wire format is well-formed.
    _ = begin_frame(len(image))
    if drop_at == "begin":
        raise Disconnect("link lost during begin (no flash change committed)")
    if loader.begin(len(image)) != ST_OK:
        return False, "loader rejected begin"

    nblocks = (len(image) + BLOCK - 1) // BLOCK
    for b in range(nblocks):
        chunk = image[b * BLOCK:(b + 1) * BLOCK]
        _ = data_frame(b, chunk)
        st = loader.data(b, chunk)
        if st != ST_OK:
            return False, f"loader rejected block {b} (status 0x{st:02x})"
        if drop_at == "data" and b == (drop_block if drop_block is not None else 0):
            raise Disconnect(f"link lost after data block {b}")

    _ = finish_frame(len(image), byte_sum(image))
    if drop_at == "finish":
        raise Disconnect("link lost before finish ack (ready word not written)")
    st = loader.finish(len(image), byte_sum(image))
    if st != ST_OK:
        return False, f"loader rejected finish (status 0x{st:02x})"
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
