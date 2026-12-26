BA5H v1 source mapping (576x448i 1bpp + SNES BRR4):

  source1.mp4 + badapple.srt     -> BADAPPLE.BA5  (Japanese Bad Apple, English outlined subs, trimmed to 218.5 s)
  source2.mp4                    -> BADENG.BA5    (English Bad Apple cover)
  source3.mp4 + badsand.srt      -> BADSAND.BA5   (TF2 Bad Sandvich, English outlined subs)
  source4.mkv + mechanisms.srt   -> MECHANIS.BA5  (Mechanisms of Omniscience, Pass 4L blur + bottom band subs)
  source5.mkv + monarch.srt      -> MONARCH.BA5   (Monarch Omega, Pass 4L blur + bottom band subs)
  galapogos-bw.mp4               -> GALAPAGO.BA5  (Galapagos B&W)
  ghostrider.mp4                 -> GHOSTRDR.BA5  (Ghostrider B&W)

BADAPPLE.uze packages BADAPPLE.BA5 (Japanese Bad Apple with English outlined subs)
so each zipped attachment stays well under 16 MB; drop BADENG.BA5 (and any other *.BA5)
onto the SD card root next to BADAPPLE.uze and the player auto-discovers them via PF_USE_DIR=1.

Generated .BA5 files are persistent caches reused by ordinary make. Use
`make -C default reencode-<name>` to regenerate an individual stream.
