# Game folder

Put your own decrypted dump here. Nothing in this folder is committed: `.gitignore` ignores
everything inside it except this file, so the layout is visible in a clone and no game data can
reach the repository.

The runtime takes this folder as its argument:

```bash
./build/src/p2boot Game/CUSA00743 --timeout 60
```

## Expected layout

```text
Game/
├── CUSA00743/          the base game: eboot.bin, sce_discmap.plt, game_data/, sce_module/, sce_sys/
└── DLC/CUSA00743/      the add-ons, one folder per add-on, each with sce_sys/param.sfo
```

`docs/GAME_FILES.md` records the measured layout and the size of each file. `python3
tools/gameinfo.py Game/CUSA00743` prints the same facts from your own dump.

## What this project does not do

It does not download, decrypt or extract game content. Bring a dump you made from your own disc
or your own purchase.
