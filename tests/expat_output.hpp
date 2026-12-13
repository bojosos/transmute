#pragma once

// Both Mac architectures run the same expat_app.c guest. Check the complete
// UTF-8 output, including callback counts and the malformed XML diagnostic.
namespace expat_fixture {
inline constexpr char expected[] =
    "Expat 2.8.5: elements 4 depth 2 attributes 4 comments 1 pi 1 cdata 1 doctype installer default 77 lines 10 "
    "text f\xC3\xBCrBlendera<b&ccaf\xC3\xA9\xE2\x98\xBA&<done> checksum 471889384\n"
    "Expat error 7 (mismatched tag) line 3; namespace urn:alchemy|c; encoding \xD1\x81\xD1\x82\n";
} // namespace expat_fixture
