#ifndef ALCHEMY_CORETEXT_H
#define ALCHEMY_CORETEXT_H
#include "../CoreGraphics/CoreGraphics.h"
typedef const struct __CTFont *CTFontRef;
typedef const struct __CTLine *CTLineRef;
#ifdef __cplusplus
extern "C" {
#endif
extern const CFStringRef kCTFontAttributeName, kCTForegroundColorAttributeName;
CTFontRef CTFontCreateWithName(CFStringRef name, CGFloat size, const CGAffineTransform *matrix);
CFStringRef CTFontCopyFamilyName(CTFontRef font);
CFStringRef CTFontCopyPostScriptName(CTFontRef font);
CGFloat CTFontGetSize(CTFontRef font);
CGFloat CTFontGetAscent(CTFontRef font);
CGFloat CTFontGetDescent(CTFontRef font);
CGFloat CTFontGetLeading(CTFontRef font);
unsigned int CTFontGetUnitsPerEm(CTFontRef font);
CFIndex CTFontGetGlyphCount(CTFontRef font);
bool CTFontGetGlyphsForCharacters(CTFontRef font, const UniChar *characters, CGGlyph *glyphs, CFIndex count);
CTLineRef CTLineCreateWithAttributedString(CFAttributedStringRef text);
CFIndex CTLineGetGlyphCount(CTLineRef line);
double CTLineGetTypographicBounds(CTLineRef line, CGFloat *ascent, CGFloat *descent, CGFloat *leading);
void CTLineDraw(CTLineRef line, CGContextRef context);
#ifdef __cplusplus
}
#endif
#endif
