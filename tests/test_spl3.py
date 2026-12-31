#!/usr/bin/env python3
"""
End-to-end verification test for rastertohp1008 + hp-laser-1008a.ppd.

1. Generates a real test PDF.
2. Runs macOS's native /usr/libexec/cups/filter/cgpdftoraster with our PPD.
3. Pipes the CUPS raster into build/rastertohp1008.
4. Parses and validates the entire SPL3/QPDL v3 output stream:
   - PJL header & "@PJL ENTER LANGUAGE = QPDL"
   - 17-byte Page Header (verifying 300-DPI grid 2480x3509 for A4, QPDL v3, 1 plane)
   - Every Band Header (0x0C, 4864x128, Algo 0x11, 0x09ABCDEF LE signature, checksum)
   - Full Algo 0x11 decompression of every band -> verifies exact uncompressed byte count
     and verifies non-blank black pixels decoded cleanly
   - Page Footer (0x01) and PJL Footer (0x09 + UEL)
"""

import os
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PPD = os.path.join(ROOT, "ppd", "hp-laser-1008a.ppd")
FILTER = os.path.join(ROOT, "build", "rastertohp1008")


def make_test_pdf(path: str) -> None:
    """Create a minimal valid single-page A4 PDF with crisp text and a rectangle."""
    stream = (
        b"0 0 0 rg\n"
        b"72 700 450 40 re f\n"
        b"BT /F1 24 Tf 72 640 Td (HP Laser 1008a Native macOS SPL3 Driver Test) Tj ET\n"
        b"BT /F1 14 Tf 72 600 Td (600 DPI QPDL v3 + Algo 0x11 Verification Page) Tj ET\n"
        b"2 w 72 560 m 522 560 l S\n"
    )
    objs = []
    objs.append(b"1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n")
    objs.append(b"2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n")
    objs.append(
        b"3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] "
        b"/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>\nendobj\n"
    )
    objs.append(
        b"4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n"
    )
    objs.append(
        f"5 0 obj\n<< /Length {len(stream)} >>\nstream\n".encode()
        + stream
        + b"\nendstream\nendobj\n"
    )

    out = bytearray(b"%PDF-1.4\n")
    offsets = [0]
    for obj in objs:
        offsets.append(len(out))
        out.extend(obj)
    xref_pos = len(out)
    out.extend(f"xref\n0 {len(objs) + 1}\n0000000000 65535 f \n".encode())
    for off in offsets[1:]:
        out.extend(f"{off:010d} 00000 n \n".encode())
    out.extend(
        f"trailer\n<< /Size {len(objs) + 1} /Root 1 0 R >>\n"
        f"startxref\n{xref_pos}\n%%EOF\n".encode()
    )
    with open(path, "wb") as f:
        f.write(out)


def decompress_algo11(payload: bytes, expected_size: int) -> bytes:
    """Reference Algo 0x11 decompressor (little-endian table)."""
    assert len(payload) >= 4 + 64 * 2, "Algo 0x11 payload too short"
    (uncomp_size,) = struct.unpack_from("<I", payload, 0)
    ptrs = struct.unpack_from("<64H", payload, 4)
    pos = 4 + 128
    out = bytearray(payload[pos : pos + uncomp_size])
    pos += uncomp_size

    while pos < len(payload):
        ctrl = payload[pos]
        pos += 1
        if ctrl & 0x80:
            assert pos < len(payload), "Truncated Algo 0x11 match token"
            b2 = payload[pos]
            pos += 1
            ptr_idx = b2 & 0x3F
            enc_len = (ctrl & 0x7F) | ((b2 & 0xC0) << 1)
            match_len = enc_len + 3
            offset = ptrs[ptr_idx]
            assert 1 <= offset <= len(out), f"Invalid back-ref offset {offset} at out len {len(out)}"
            for _ in range(match_len):
                out.append(out[-offset])
        else:
            lit_len = ctrl + 1
            assert pos + lit_len <= len(payload), "Truncated Algo 0x11 literal run"
            out.extend(payload[pos : pos + lit_len])
            pos += lit_len

    assert len(out) == expected_size, f"Decompressed size {len(out)} != expected {expected_size}"
    return bytes(out)


def verify_spl3(data: bytes) -> None:
    marker = b"@PJL ENTER LANGUAGE = QPDL\n"
    idx = data.find(marker)
    assert idx != -1, "Missing @PJL ENTER LANGUAGE = QPDL"
    assert data.startswith(b"\x1b%-12345X"), "Missing UEL prefix"
    pjl = data[: idx + len(marker)].decode("ascii")
    print("PJL Header OK:\n" + pjl.strip())

    pos = idx + len(marker)

    # 17-byte Page Header
    assert pos + 17 <= len(data), "Truncated page header"
    ph = data[pos : pos + 17]
    pos += 17
    sig = ph[0]
    yres = ph[1] * 100
    copies = (ph[2] << 8) | ph[3]
    paper_type = ph[4]
    hdr_w = (ph[5] << 8) | ph[6]
    hdr_h = (ph[7] << 8) | ph[8]
    paper_src = ph[9]
    duplex = ph[11]
    qpdl_ver = ph[14]
    planes = ph[15]
    xres = ph[16] * 100

    print(
        f"Page Header: res={xres}x{yres}, copies={copies}, paperType={paper_type}, "
        f"hdr300={hdr_w}x{hdr_h}, src={paper_src}, duplex={duplex}, "
        f"qpdlVer={qpdl_ver}, planes={planes}"
    )
    assert sig == 0x00, f"Bad page sig {sig:#x}"
    assert xres == 600 and yres == 600, f"Unexpected resolution {xres}x{yres}"
    assert paper_type == 2, f"Expected A4 paperType=2, got {paper_type}"
    assert hdr_w == 2480 and hdr_h in (3507, 3508, 3509), f"Bad 300-DPI header dims {hdr_w}x{hdr_h}"
    assert qpdl_ver == 3, f"Expected QPDL v3, got {qpdl_ver}"
    assert planes == 1, f"Expected 1 plane, got {planes}"

    band_count = 0
    total_black_bits = 0

    while pos < len(data) and data[pos] == 0x0C:
        bh = data[pos : pos + 11]
        pos += 11
        band_nr = bh[1]
        bw_px = (bh[2] << 8) | bh[3]
        bh_px = (bh[4] << 8) | bh[5]
        comp = bh[6]
        data_size = struct.unpack_from(">I", bh, 7)[0]

        assert bw_px == 4864, f"Expected A4 600dpi band width 4864, got {bw_px}"
        assert bh_px == 128, f"Expected band height 128, got {bh_px}"
        assert comp == 0x11, f"Expected compression 0x11, got {comp:#x}"
        assert pos + data_size <= len(data), "Truncated band payload"

        sig_bytes = data[pos : pos + 4]
        (sig_le,) = struct.unpack("<I", sig_bytes)
        assert sig_le == 0x09ABCDEF, f"Bad endianness signature {sig_le:#010x}"

        comp_payload = data[pos + 4 : pos + data_size - 4]
        (csum_rx,) = struct.unpack(">I", data[pos + data_size - 4 : pos + data_size])
        csum_calc = (sum(sig_bytes) + sum(comp_payload)) & 0xFFFFFFFF
        assert csum_rx == csum_calc, f"Band {band_nr} checksum mismatch: {csum_rx:#x} != {csum_calc:#x}"

        expected_raw = (bw_px // 8) * bh_px
        raw_inv = decompress_algo11(comp_payload, expected_raw)
        # Un-invert: Algo 0x11 stores ~pixels (0xFF=white, 0x00=black)
        black_bits = sum((~b & 0xFF).bit_count() for b in raw_inv)
        assert black_bits > 0, f"Band {band_nr} decoded as completely blank!"
        total_black_bits += black_bits

        pos += data_size
        band_count += 1
        print(
            f"  Band #{band_nr:02d}: {bw_px}x{bh_px}, comp={len(comp_payload)}B "
            f"(ratio {expected_raw / len(comp_payload):.1f}x), black_px={black_bits}, csum OK"
        )

    assert band_count >= 2, f"Expected multiple non-empty bands, got {band_count}"
    assert total_black_bits > 100000, f"Expected rich test graphics, got {total_black_bits} black pixels"

    # Page Footer
    assert data[pos : pos + 3] == b"\x01\x00\x01", f"Bad page footer: {data[pos:pos+3]!r}"
    pos += 3

    # PJL Footer
    assert data[pos:] == b"\x09\x1b%-12345X", f"Bad PJL footer: {data[pos:]!r}"
    print(f"\nALL CHECKS PASSED! {band_count} bands decompressed & verified ({total_black_bits:,} black pixels).")


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        pdf_path = os.path.join(tmp, "test.pdf")
        ras_path = os.path.join(tmp, "test.ras")
        spl_path = os.path.join(tmp, "test.spl")

        make_test_pdf(pdf_path)

        env = os.environ.copy()
        env["PPD"] = PPD

        # Step 1: macOS cgpdftoraster -> CUPS raster
        with open(ras_path, "wb") as ras_out:
            p1 = subprocess.run(
                [
                    "/usr/libexec/cups/filter/cgpdftoraster",
                    "1", "testuser", "TestPage", "1", "PageSize=A4 Resolution=600dpi", pdf_path,
                ],
                stdout=ras_out,
                stderr=subprocess.PIPE,
                env=env,
                check=False,
            )
        if p1.returncode != 0:
            print("cgpdftoraster failed:", p1.stderr.decode(errors="replace"), file=sys.stderr)
            return 1
        print(f"cgpdftoraster produced {os.path.getsize(ras_path):,} bytes of CUPS raster")

        # Step 2: rastertohp1008 -> SPL3
        with open(spl_path, "wb") as spl_out:
            p2 = subprocess.run(
                [
                    FILTER,
                    "1", "testuser", "TestPage", "1", "PageSize=A4 Resolution=600dpi", ras_path,
                ],
                stdout=spl_out,
                stderr=subprocess.PIPE,
                env=env,
                check=False,
            )
        print("rastertohp1008 stderr:\n" + p2.stderr.decode(errors="replace").strip())
        if p2.returncode != 0:
            return 1

        with open(spl_path, "rb") as f:
            spl_data = f.read()
        print(f"rastertohp1008 produced {len(spl_data):,} bytes of SPL3")

        # Step 3: Verify entire binary SPL3 stream & Algo 0x11 round-trip
        verify_spl3(spl_data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
