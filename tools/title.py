# SPDX-License-Identifier: MIT
"""Engine entry for title data, build and packaging."""
import argparse,json,sys
from pathlib import Path

def main(argv=None):
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--title',type=Path,required=True,help='Consumer product.json')
    parser.add_argument('command',choices=('add','build','package'))
    args,remaining=parser.parse_known_args(argv)
    if args.command=='add':
        add=argparse.ArgumentParser();add.add_argument('--output',type=Path,required=True)
        options=add.parse_args(remaining)
        import maintainer_tools
        from title_template import create
        output=create(args.title,options.output,'wii')
        # build.py stages the consumer's notices separately from the engine.
        # Only seed new shells. Existing titles retain their own terms.
        license_file=output/'LICENSE'
        if not license_file.exists():
            license_file.write_bytes((Path(__file__).resolve().parents[1]/'LICENSE').read_bytes())
        notice=output/'LICENSING.md'
        if not notice.exists():
            notice.write_text(
                '# Title licensing\n\n'
                'Original configuration and hook code in this title project use the '
                'GNU General Public License, version 3 or later. See [LICENSE](LICENSE).\n\n'
                'WiiLLR and its dependencies retain their own [notices](wiillr/LICENSING.md). '
                'The game and its assets belong to their respective owners. '
                'This license grants no rights to those materials.\n',encoding='utf-8')
        print(output)
        return 0
    product=json.loads(args.title.read_text(encoding='utf-8'))
    common=['--product',product['engine_product'],'--product-file',str(args.title.resolve())]
    if args.command=='build':
        from build import main as build
        return build([*common,*remaining])
    from package_release import main as package
    return package([*common,'--repo',str(args.title.resolve().parent),*remaining])

if __name__=='__main__':raise SystemExit(main())
