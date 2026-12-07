"""Original-file exclusions for Tomba's declared regional native-cache scope."""
import hashlib


def declare_exclusions(profile, disc, reason):
    """Keep undeclared retail code files out of generic overlay discovery.

    These regional caches predate the shared pipeline and have bounded image
    sets. Their declared images and byte guards remain unchanged; the shared
    pipeline verifies each excluded original file against its full SHA256.
    """
    declared = set()
    for image in profile['images']:
        declared.update(name.upper() for name in image.get('files', []))
        if 'file' in image:
            declared.add(image['file'].upper())
        declared.update(extent['file'].upper() for extent in image.get('extents', []))

    excluded = []
    for name in sorted(disc.files):
        # The retail regional discs keep executable images in EXE, SYSTEM,
        # and AREA directories. Duplicate AREA copies need no extra producer.
        code_file = (name.startswith('EXE/') and name.endswith('.EXE')) or (
            (name.startswith('SYSTEM/') or name.startswith('AREA')) and name.endswith('.BIN'))
        if code_file and name not in declared:
            excluded.append(dict(file=name,
                sha256=hashlib.sha256(disc.read(name)).hexdigest(), reason=reason))
    profile['excluded_files'] = excluded
