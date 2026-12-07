"""Recover original-disc AOT metadata; compilation belongs to the shared engine."""
import argparse,hashlib,json,struct,sys
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.path[:0]=[str(ROOT/"eu2"),str(ROOT/"eu"),str(ROOT/"tools"),str(ROOT/"psxrecomp/tools")]
import aot_overlay_pipeline as pipeline
from probe_eu_title_layouts import find_tables
from revisions import PROFILES,active
from aot_scope import declare_exclusions
LANGUAGES={"en":0,"es":5,"pt":6,"sv":7,"da":8}

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output",type=Path,required=True)
    parser.add_argument("--scope",choices=("startup","opening","full"),default="opening")
    parser.add_argument("--languages",nargs="+",default=["en","es","pt","sv","da"])
    parser.add_argument("--all-areas",action="store_true")
    args=parser.parse_args()
    args.output=args.output.resolve()
    if not args.output.is_relative_to(ROOT/"build"):
        parser.error("profile output must remain in the build tree")
    args.output.parent.mkdir(parents=True,exist_ok=True)
    disc = pipeline.Disc(ROOT/'disc/eu2/disc.cue')
    profile = dict(schema='psxrecomp AOT methods v1', game_id='SCES-01331',
        disc_hashes={'sha1': PROFILES[active()]['sha1']}, strict_bounds=True, bios_resident=False, checks=[], images=[])
    pipeline.check_disc(profile, disc, ROOT/'disc/eu2/disc.cue')
    for language in args.languages:
        i = LANGUAGES[language]
        name = f'EXE/MAIN{i}.EXE'
        raw = disc.read(name)
        entry, base, size = (struct.unpack_from('<I', raw, p)[0] for p in (16,24,28))
        if not raw.startswith(b'PS-X EXE') or len(raw) != size+2048:
            raise ValueError(f'Invalid executable extent: {name}')
        profile['images'].append(dict(method='fixed_address_extents', file=name,
            extents=[dict(file=name,file_offset=2048,base=hex(base),address=hex(base),
                load_addr=hex(base),size=size,sha256=hashlib.sha256(raw[2048:]).hexdigest())],
            load_addr=hex(base),allow_missing=True,entries=[hex(entry)]))
        tables = find_tables(disc.read(f'SYSTEM/X{i}00.BIN'))
        if len(tables) != 1:
            raise ValueError(f'Ambiguous language overlay base: {language}')
        _, link_base, _ = tables[0]
        # Locate the retail type-F0 load arm independently in each MAIN.
        words = struct.unpack('<%dI' % (size//4), raw[2048:])
        candidates = []
        for n in range(len(words)-6):
            if words[n] != 0x240200F0:
                continue
            for k in range(n+1,n+6):
                if words[k] >> 16 == 0x3C06 and words[k+1] >> 16 == 0x24C6:
                    lo = words[k+1] & 65535
                    value = ((words[k] & 65535) << 16) + lo - (65536 if lo & 32768 else 0)
                    if value == link_base:
                        candidates.append({hex(base+j*4):hex(words[j]) for j in (n,k,k+1)})
        if len(candidates) != 1:
            raise ValueError(f'Unverified original overlay loader: {language}')
        profile['checks'].append(dict(method='words',file=name,base=hex(base),file_offset=2048,
                                      values=candidates[0]))
        names = [f'SYSTEM/D{i}SPSUB{s}.BIN' for s in ('','2','3')]
        names += [f'SYSTEM/I{i}NFO{s}.BIN' for s in ('','2','3')]
        names += [f'SYSTEM/O{i}PTSUB0.BIN']
        # Shared discovery currently emits overlapping producer ranges for
        # the Portuguese game-over image. Preserve retail interpreter fallback;
        # never bypass the compiler's provenance checks to force a native DLL.
        if language != 'pt':
            names += [f'SYSTEM/G{i}OVER.BIN']
        names += [f'SYSTEM/X{i}{area:02d}.BIN' for area in (0,1)]
        for name in names:
            profile['images'].append(dict(method='fixed_address_files',files=[name],
                                           load_addr=hex(link_base),allow_missing=True))
        print(language, 'MAIN', i, 'entry', hex(entry), 'overlay base', hex(link_base), flush=True)
    profile['expected_records'] = len(profile['images'])
    declare_exclusions(profile, disc,
        'Outside the declared EU2 language/opening native-cache scope, including the existing Portuguese game-over fallback; original behavior is retained.')
    args.output.write_text(json.dumps(profile,indent=2))

if __name__=="__main__":main()
