# SPDX-License-Identifier: MIT
"""Engine entry for title data, build and packaging."""
import argparse,sys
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
        print(create(args.title,options.output,'wii'));return 0
    from product import read_product
    product=read_product(args.title)
    common=['--product',product['engine_product'],'--product-file',str(args.title.resolve())]
    if args.command=='build':
        from build import main as build
        return build([*common,*remaining])
    from package_release import main as package
    return package([*common,'--repo',str(args.title.resolve().parent),*remaining])

if __name__=='__main__':raise SystemExit(main())
