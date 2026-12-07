"""Recover original-disc AOT metadata; compilation belongs to the shared engine."""
import argparse,hashlib,json,struct,sys
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.path[:0]=[str(ROOT/"eu2"),str(ROOT/"eu"),str(ROOT/"tools"),str(ROOT/"psxrecomp/tools")]
import aot_overlay_pipeline as pipeline
from probe_eu_title_layouts import find_tables
from aot_scope import declare_exclusions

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
    cue=ROOT/'disc/Tombi! (Europe) (En,Fr,De,It,Nl) (Rev 1).cue'
    disc=pipeline.Disc(cue)
    profile=dict(schema='psxrecomp AOT methods v1',game_id='SCES-01330',
        disc_hashes={'sha1':'2505d958b4439d04844cadd3f968fc7432a48e00'},
        strict_bounds=True,bios_resident=False,checks=[],images=[])
    pipeline.check_disc(profile,disc,cue)
    entries=disc.files
    # MAIN payload addresses/entry points come from their actual headers.
    for language in range(5):
        name=f'EXE/MAIN{language}.EXE';raw=disc.read(name)
        entry,base,size=(struct.unpack_from('<I',raw,p)[0] for p in (0x10,0x18,0x1C))
        body=raw[2048:2048+size]
        profile['images'].append(dict(method='fixed_address_extents',file=name,
            extents=[dict(file=name,file_offset=2048,base=hex(base),address=hex(base),load_addr=hex(base),size=size,
                          sha256=hashlib.sha256(body).hexdigest())],
            load_addr=hex(base),allow_missing=True,entries=[hex(entry)]))
    seen=set()
    for language in range(5):
        xfile=f'SYSTEM/X{language}00.BIN'
        tables=find_tables(disc.read(xfile))
        if len(tables)!=1:raise ValueError(f'Ambiguous actual EU link base: {xfile}')
        _,base,_=tables[0]
        mainfile=f'EXE/MAIN{language}.EXE';main=disc.read(mainfile)
        # Loader's type-F0 arm: compare F0 then form a2 = the exact link base.
        words={0x8004F614:0x240200F0,0x8004F624:0x3C06800F,
               0x8004F628:0x24C60000|(base&0xFFFF)}
        for address,word in words.items():
            if struct.unpack_from('<I',main,address-0x80010000+2048)[0]!=word:
                raise ValueError(f'Unverified EU loader: {mainfile} {address:X}')
        profile['checks'].append(dict(method='words',file=mainfile,base='0x80010000',
            file_offset=2048,values={hex(k):hex(v) for k,v in words.items()}))
        names=[f'SYSTEM/D{language}SPSUB{s}.BIN' for s in ('','2','3')]
        names += [f'SYSTEM/I{language}NFO{s}.BIN' for s in ('','2','3')]
        names += [f'SYSTEM/O{language}PTSUB0.BIN',f'SYSTEM/G{language}OVER.BIN']
        areas={'startup':[0], 'opening':[0,1],
               'full':[0,1,2,3,4,5,6,8,9,10,11,13,14,16,17,18,19]}[args.scope]
        names += [f'SYSTEM/X{language}{area:02d}.BIN' for area in areas]
        for name in names:
            raw=disc.read(name);key=(base,hashlib.sha256(raw).hexdigest())
            if key in seen:continue
            seen.add(key)
            profile['images'].append(dict(method='fixed_address_files',files=[name],
                load_addr=hex(base),allow_missing=True))
    profile['expected_records']=len(profile['images'])
    declare_exclusions(profile, disc,
        'Outside the declared EU1 language/opening native-cache scope; original behavior is retained.')
    profile_path=args.output;profile_path.write_text(json.dumps(profile,indent=2)+'\n')
    # Every recipe is recovered from declared original sources using the
    # framework's supported missing-image discovery and original-byte audit.

if __name__=="__main__":main()
