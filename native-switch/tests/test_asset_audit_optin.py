#!/usr/bin/env python3
"""Guard the startup manifest prep against accidentally gating required work."""

from pathlib import Path
import re


root = Path(__file__).resolve().parents[1]
backend = (root / "source/gfx/gfx_backend.cpp").read_text(encoding="utf-8")
filesystem = (root / "source/guest_filesystem.cpp").read_text(encoding="utf-8")

assert "bool assetAudit = false;" in backend
assert re.search(r'if \(std::strcmp\(key, "assetaudit"\) == 0\)\s*\{'
                 r'\s*s_conf\.assetAudit = parseSwitch\(value\);', backend)
assert re.search(r'bool gfxAssetAuditEnabled\(\)\s*\{\s*ensureResolved\(\);'
                 r'\s*return s_conf\.assetAudit;', backend)

mount = filesystem.split("ExternalDataStatus mountExternalData() {", 1)[1]
mount = mount.split("\nvoid unmountExternalData()", 1)[0]
prepared = mount.index("buildRewrittenAssetLists();")
gate = re.search(r'if \(assetAudit\)\s*\{\s*'
                 r'censusAssetListDigests\(\);\s*censusAssetListInventory\(\);\s*'
                 r'auditAssetDigestInvariant\(\);\s*\}', mount)
assert gate is not None and gate.start() > prepared
assert 'assetAudit = rr3::gfxAssetAuditEnabled();' in mount[prepared:gate.start()]
assert "repairInstalledCopies(&repaired, &checked);" in mount[:prepared]
assert "buildConsistentBaseList(&rewritten, &unresolved);" in mount[:prepared]
assert "buildConsistentGuiBaseList(&rewritten, &kept);" in mount[:prepared]
assert '"stage=asset-preparation-done audit=skipped"' in mount[prepared:gate.start()]
print("PASS: asset-list preparation always runs before the opt-in startup audit")
