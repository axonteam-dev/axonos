#!/usr/bin/env python3
"""Check BIOS and UEFI sfdisk layouts against disposable images."""
from pathlib import Path
import shutil
import subprocess
import tempfile

script = (Path(__file__).resolve().parents[1] / "tools/axon-install-disk.sh").read_text()
assert script.count('sfdisk --wipe always "$DISK" <<EOF\n') == 2
assert script.index('[ -f "$MEDIA/boot/axon" ]') < script.index('sfdisk --wipe always "$DISK"')
assert script.index('[ -f "$MEDIA/boot/initfs.sfs" ]') < script.index('sfdisk --wipe always "$DISK"')
assert 'linux /boot/axon root=$ROOT_PART ' in script
assert 'initrd /boot/initfs.sfs' in script
if not shutil.which("sfdisk"):
    raise SystemExit("sfdisk required for installer partition test")
with tempfile.TemporaryDirectory(prefix="axon-installer-partition-") as tmp:
    layouts = [
        ('label: dos\nunit: sectors\n\nstart=2048, type=83, bootable\n', "dos", 1),
        ('label: gpt\nunit: sectors\n\n'
         'start=2048, size=1048576, type=U, name="AXONEFI"\n'
         'start=1050624, type=L, name="AXONROOT"\n', "gpt", 2),
    ]
    import json
    for index, (layout, label, expected_count) in enumerate(layouts):
        disk = Path(tmp) / f"disk-{index}.img"
        with disk.open("wb") as image:
            image.truncate(4 * 1024 * 1024 * 1024)
        subprocess.run(["sfdisk", "--wipe", "always", str(disk)], input=layout,
                       text=True, check=True, capture_output=True)
        result = subprocess.run(["sfdisk", "--json", str(disk)], text=True,
                                check=True, capture_output=True)
        table = json.loads(result.stdout)["partitiontable"]
        assert table["label"] == label
        assert len(table["partitions"]) == expected_count
        if label == "dos":
            part = table["partitions"][0]
            assert part["start"] == 2048 and part["type"].lower() == "83"
            assert part["bootable"] is True
        else:
            assert table["partitions"][0]["type"].lower() == \
                "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
            assert table["partitions"][1]["name"] == "AXONROOT"
print("PASS: BIOS/MBR and UEFI/GPT layouts on disposable images")
