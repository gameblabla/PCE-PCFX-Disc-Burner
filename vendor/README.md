# Vendored disc-writing sources

The GUI builds its backend executables from these source archives. The archives
are retained unchanged so builds do not fetch source over the network.

| Archive | Upstream source | SHA-256 | License |
| --- | --- | --- | --- |
| `cdrdao-1.2.6.tar.bz2` | [Cdrdao 1.2.6 on SourceForge](https://sourceforge.net/projects/cdrdao/files/rel_1_2_6/cdrdao-1.2.6.tar.bz2/) | `0cf29e1183ffd8e4d167c403d7a6ea2109a2dd4cd97e61f80417cf1373220ff4` | GPL-2.0 |
| `cdrtools-3.02a09.tar.bz2` | [CDRtools 3.02a09 on SourceForge](https://sourceforge.net/projects/cdrtools/files/alpha/cdrtools-3.02a09.tar.bz2/) | `aa28438f458ef3f314b79f2029db27679dae1d5ffe1569b6de57742511915e81` | See the archive’s CDDL, GPL, and LGPL notices |

The generated `cdrdao`, `cdrecord`, and `readcd` executables are placed in the
build tree's `backends/` directory and installed beside the application under
`bin/backends/`. The source archives are never modified by the build.
