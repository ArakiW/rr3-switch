#!/usr/bin/env python3
"""Release-contract checks for the formal Switch NRO and embedded core DSOs."""

from pathlib import Path
import re
import struct


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    nro_path = root / "rr3-native-rehost.nro"
    nacp_path = root / "rr3-native-rehost.nacp"
    nro = nro_path.read_bytes()
    nacp = nacp_path.read_bytes()

    # THE VERSION COMES FROM THE ONE PLACE THAT OWNS IT.  The .nmeta is the
    # NSP's identity, and the Makefile's APP_VERSION is the NRO's; the two
    # are checked against each other by test_dashboard_contract.py.  Here
    # the contract is that BOTH artifacts carry that version -- so the test
    # reads it instead of carrying a copy that went stale on every bump.
    nmeta = (root / "rr3.nmeta").read_text(encoding="utf-8")
    match = re.search(r"<DisplayVersion>([^<]+)</DisplayVersion>", nmeta)
    assert match, "the .nmeta has no DisplayVersion"
    version = match.group(1).encode()

    assert nro[0x10:0x14] == b"NRO0"
    assert version in nro
    assert b"--rr3-renderer" in nro
    assert b"--rr3-renderer-result=" in nro
    assert "简体中文本地化".encode() in nro
    assert b"--rr3-console" in nro
    assert b"Switching the default NWindow" not in nro

    assert len(nacp) == 0x4000
    assert nacp[0x3035] == 0, f"expected NRO NACP VideoCapture (0x3035) == 0, got {nacp[0x3035]}"
    assert "<VideoCapture>Manual</VideoCapture>" in nmeta, (
        "rr3.nmeta must explicitly set <VideoCapture>Manual</VideoCapture> "
        "so AuthoringTool emits control.nacp[0x3035]=1 (Manual TransferMemory capture, "
        "avoiding 0x02 Auto which crashes am with 2128-0007)"
    )
    cfw_npdm_json = (root / "rr3-cfw-npdm.json").read_text(encoding="utf-8")
    assert '"grc:d"' in cfw_npdm_json, (
        "rr3-cfw-npdm.json must permit grc:d service access for custom-duration SD recording"
    )
    assert '"0x4b"' in cfw_npdm_json and '"0x4c"' in cfw_npdm_json, (
        "rr3-cfw-npdm.json must permit svcCreateCodeMemory (0x4b) and svcControlCodeMemory (0x4c)"
    )
    assert '"0x200000"' in cfw_npdm_json, (
        "rr3-cfw-npdm.json must permit SdCard FAH access (0x200000)"
    )
    assert b"RR3 Native Rehost\0" in nacp
    assert b"Native Port Lab\0" in nacp
    assert version + b"\0" in nacp

    embedded_size = 0
    for name in (
        "libRealRacing3.so",
        "libNimble.so",
        "libfmodex.so",
        "libc++_shared.so",
    ):
        image = (root / "romfs" / name).read_bytes()
        assert image[:4] == b"\x7fELF", name
        assert image[4] == 2, name  # ELFCLASS64
        assert struct.unpack_from("<H", image, 18)[0] == 183, name  # EM_AARCH64
        embedded_size += len(image)

    assert len(nro) > embedded_size
    depot = root / "romfs" / "original" / ".depot"
    assert (depot / "text_cn-Hans.txt").read_bytes()[:3] == b"\x86\x5f\xed"
    assert b"Chinese simplified,cn-Hans" in (depot / "langs.utf8").read_bytes()
    transitions = (depot / "MenuTransitions.xml").read_text(encoding="utf-8")
    assert '<KeyFrame start="0" end="40"/>' in transitions
    assert '<KeyFrame start="0" end="90"/>' in transitions
    for font in (
        "ConduitITCPro-Regular.otf",
        "ConduitITCPro-Bold.otf",
        "EurostileLTStd-Bold.otf",
        "NotoSansCJKsc-RR3Bootstrap.otf",
        "r3_symbols.ttf",
        "r3_decals.ttf",
    ):
        assert (root / "romfs" / "ui" / font).stat().st_size > 20_000
    print(
        f"PASS: NRO/NACP {match.group(1)}, native zh-Hans UI assets and external-data contract, "
        f"4 AArch64 core DSOs ({len(nro)} bytes)"
    )


if __name__ == "__main__":
    main()
