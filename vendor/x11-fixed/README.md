# X.Org 6x13 terminal fonts

The two unmodified PCF files are from Alpine x86_64
`font-misc-misc-1.1.3-r1`, built from the
[X.Org font-misc-misc 1.1.3 release](https://www.x.org/releases/individual/font/font-misc-misc-1.1.3.tar.xz).
That source archive has SHA-256
`79abe361f58bb21ade9f565898e486300ce1cc621d5285bec26e14b6a8618fed`.
The upstream COPYING and the files' own copyright properties identify these
fonts as public domain. The binary PCF input hashes are pinned in
`subsystems/linux/profile/fixed_font.py`.

Regenerate the runtime tables from the repository root:

```sh
python3 subsystems/linux/profile/fixed_font.py > subsystems/linux/x11/fixed_font.inc
```

The regular 6×13 face is Alpine's `fixed` alias. The bold one answers the
matching bold XLFD. These are the ISO8859-1 versions, which retain the
traditional line-drawing glyphs below ASCII space. Neither the PCF files
nor a PCF decoder are required by the shipped server at runtime.
