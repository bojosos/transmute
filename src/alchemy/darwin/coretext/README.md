# CoreText

**Covers:** fonts and font descriptors over `host::gpu` (DirectWrite on win32;
Pango, FreeType, fontconfig and HarfBuzz on linux), attributed strings,
lines, frames and the typesetter. NSFont, NSFontManager and AppKit's text
attribute keys are CoreText's (`font_exports.cpp`), as is NSAttributedString
in alchemy-fx (`attributed.cpp`).

**Headless:** `coretext_headless.cpp` and `attributed_string_headless.cpp`
(alchemy.exe only), empty `coretext_fx.cpp` and `attributed_string_fx.cpp`
in alchemy-fx (`darwin/shells.hpp`, `darwin/foundation/headless_shells.hpp`).

**Host dependencies:** `host::gpu` fonts and text layout (DirectWrite on
win32, `dwrite.dll` loaded at run time; Pango/FreeType/fontconfig/HarfBuzz on
linux); drawing goes through CoreGraphics.

**Glyph names** come from the 'post' table (formats 1.0, 2.0 and 2.5): a
face without them (format 3.0, CFF fonts) names no glyphs.

**Font manager:** fonts registered by URL stay registered for the life of
the process (the host cannot remove them): unregistering fails with
kCTFontManagerErrorInUse, or kCTFontManagerErrorNotRegistered for a file
never registered. Registration errors are CFErrors of
kCTFontManagerErrorDomain. Font descriptors from a URL name the file's
first face; making a font from one registers the file. There are no
downloadable font assets (kCTFontManagerErrorAssetNotFound), and
auto-activation settings are kept per process only.

**Paragraph styles:** NSParagraphStyle's header level, line break strategy,
tightening factor (0.05 by default), default hyphenation and text lists are
kept and copied; lines are not hyphenated or tightened. Text blocks (tables)
are not laid out, so setting any stops explicitly.

**NSFont and NSFontDescriptor:** CGGlyph advances and bounds, the covered
character set (the Basic Multilingual Plane), the matrix with the size in it
(+fontWithName:matrix:, -textTransform; NSFontIdentityMatrix is 12 points),
the user fonts set for the process, descriptors by family, face, matrix
and added attributes, matching by mandatory keys, the default and
monospaced system designs (serif and rounded are nil, as for an unavailable
design). System font widths other than standard stop explicitly.

**Adaptive image glyphs:** CTFontGetTypographicBoundsForAdaptiveImageProvider
answers a square of the font's ascent + descent standing on the baseline (an
Alchemy sizing: no metric is documented), and
CTFontDrawImageFromAdaptiveImageProviderAtPoint draws the provider's image
for that square at the context's device scale. Line layout does not place
them (kCTAdaptiveImageProviderAttributeName is kept, not laid out).

**Not provided yet:** CTGlyphInfo (the host's line layout has no glyph
substitutions), CTRubyAnnotation, OpenType font feature queries
(`CTFontDescriptorCreateCopyWithFeature`; `CTFontCopyFeatures` answers NULL),
and `CTFontManagerCopyAvailableFontURLs`.

**Unsupported (explicit failures):** for example CTFramesetterCreateFrame
with a non-rectangular path, decimal tab stops, and live mutable string
proxies (-mutableString, CFAttributedStringGetMutableString).

**Run delegates:** a CTRunDelegate (kCTRunDelegateAttributeName) sizes its
run: the run's characters are laid out as no-break spaces, measured and
spaced to the delegate's width (so line breaking sees it), the run takes the
delegate's ascent and descent and draws nothing; the delegate's dealloc runs
when it is released. Font collections keep query and exclusion descriptors
(mutable copies, matching less the excluded names, font attributes per
match). Matching is by font:
* CTFontDescriptorCreateMatchingFontDescriptors and the collections answer
  one normalized descriptor per matching face. It carries the PostScript,
  family, style and display names, the size and the traits dictionary
  (symbolic, weight, width, slant), which font maps such as Pango's read.
* A family alone matches every face of the family, only the bold / italic
  ones when the descriptor has those symbolic traits, and nothing when the
  family is unknown.
* The available-fonts collection queries each family, so it answers every
  face.
* Exclusions apply to the matches, by PostScript name or family.

**Attribute keys the apps bind (values unverified):**
* kCTFontEnabledAttribute (LibreOffice), kCTFontCharacterSetAttribute (ffmpeg,
  HandBrake, mpv, VLC) and kCTFontFeaturesAttribute (Inkscape, darktable) follow
  the NSCT naming of the documented keys ("NSCTFont...Attribute").
* kCTFontOpenTypeFeatureTag / Value (Audacity, mpv) are "CTFeatureOpenTypeTag"
  / "CTFeatureOpenTypeValue".
* The documentation gives none of these values. The descriptors read none of
  them, and CTFontCopyFeatures answers NULL ('feat' descriptions are not read).

The font manager makes descriptors from font data, orders family
names case-insensitively, and keeps fonts enabled (disabling stops
explicitly). Not provided yet: CTGlyphInfo, ruby annotations, font features.

## Moved from darwin/identities/

* `font_data.cpp`: kCTFontLanguagesAttribute and CTFontManagerCreateFontDescriptorFromData (the support kit).
