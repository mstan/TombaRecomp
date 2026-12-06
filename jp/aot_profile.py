"""Recover original-disc AOT metadata; compilation belongs to the shared engine."""
import argparse,hashlib,json,struct,sys
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
sys.path[:0]=[str(ROOT/"eu2"),str(ROOT/"eu"),str(ROOT/"tools"),str(ROOT/"psxrecomp/tools")]
import aot_overlay_pipeline as pipeline
from aot_scope import declare_exclusions
BASE=0x800E9AF8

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
    disc=pipeline.Disc(ROOT/'disc/jp/disc.cue')
    profile=dict(schema='psxrecomp AOT methods v1',game_id='SLPS-01144',disc_hashes={'sha256':'fb5b8ea9e3bd328e88a6b8b8ecb0b493d0dda5a9b5f732a7a6e4c9b146d9cd2b'},strict_bounds=True,bios_resident=False,images=[],checks=[])
    pipeline.check_disc(profile,disc,ROOT/'disc/jp/disc.cue')
    boot=disc.read('SLPS_011.44');assert hashlib.sha1(boot).hexdigest()=='07d577698ad31ec1a69b9d7b80a7c3f90b650888'
    # Exact original type-F0 destination materialization, also confirmed by the
    # byte-matched Japan decompilation profiles. Never reuse a US/EU address.
    pc=0x8002025C;values={hex(pc):'0x3c06800f',hex(pc+4):'0x24c69af8'}
    for address,value in values.items():assert struct.unpack_from('<I',boot,int(address,16)-0x80010000+2048)[0]==int(value,16)
    profile['checks']=[dict(method='words',file='SLPS_011.44',base='0x80010000',file_offset=2048,values=values)]
    # The original overlay class is loaded at BASE; original data and code are
    # guarded against their full source bytes by the shared pipeline.
    names=['SYSTEM/'+n+'.BIN' for n in ['DSPSUB','DSPSUB2','DSPSUB3','INFO','INFO2','INFO3','OPTSUB00']]
    names += [f'SYSTEM/X{i:02d}.BIN' for i in ([0,1,2,3,4,5,6,8,9,10,11,13,14,16,17,18,19] if args.all_areas else [0,1])]
    contracts=json.loads((ROOT/'jp/overlay-contracts.json').read_text())['images']
    for name in names:
     spec=dict(method='fixed_address_files',files=[name],load_addr=hex(BASE),allow_missing=True)
     if name in contracts:
      contract=contracts[name];assert hashlib.sha256(disc.read(name)).hexdigest()==contract['sha256']
      spec['excluded_ranges']=contract['excluded_ranges']
     profile['images'].append(spec)
    profile['expected_records']=len(names)
    declare_exclusions(profile, disc,
        'Outside the declared Japan native-cache image set; original behavior is retained.')
    args.output.write_text(json.dumps(profile,indent=2)+'\n')

if __name__=="__main__":main()
