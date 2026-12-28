"""Rebuild the three private-use menu icons with fontTools. Coordinates are in a 1000 unit square."""
from pathlib import Path

from fontTools.fontBuilder import FontBuilder
from fontTools.misc.transform import Transform
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.svgLib.path import parse_path

# The two layers of the NeuralAlias mark share an origin so the eye can follow the scene colour.
paths = {
    "eagle": "M86 538 Q83 420 218 287 L177 304 Q200 210 354 142 Q580 24 779 218 Q874 307 851 385 Q993 504 898 611 Q922 499 720 520 L796 534 Q681 530 623 650 Q582 743 439 752 Q272 784 179 903 Q153 704 455 617 Q203 607 111 771 Q66 593 192 485 Q133 498 86 538 Z M369 328 Q460 298 511 353 Q538 484 670 448 Q750 438 783 405 Q737 400 689 365 Q492 236 369 328 Z M804 468 Q823 453 842 450 Q866 441 839 428 Q815 423 804 468 Z",
    "eye": "M594 332 Q634 349 678 378 Q648 451 590 406 Q563 372 594 332 Z",
    "sliders": "M50 262 H580 V170 H662 V262 H940 V340 H662 V432 H580 V340 H50 Z M50 646 H300 V554 H382 V646 H940 V724 H382 V816 H300 V724 H50 Z",
}

glyphs = {".notdef": TTGlyphPen(None).glyph()}
for name, path in paths.items():
    pen = TTGlyphPen(None)
    parse_path(path, TransformPen(pen, Transform(1, 0, 0, -1, 0, 900)))
    glyphs[name] = pen.glyph()

font = FontBuilder(1000, isTTF=True)
font.setupGlyphOrder(list(glyphs))
font.setupCharacterMap({0xE000 + i: name for i, name in enumerate(paths)})
font.setupGlyf(glyphs)
font.setupHorizontalMetrics({name: (1000, getattr(glyph, "xMin", 0)) for name, glyph in glyphs.items()})
font.setupHorizontalHeader(ascent=900, descent=-100)
font.setupNameTable({"familyName": "NeuralAlias Ember", "styleName": "Regular",
                     "psName": "NeuralAliasEmber", "fullName": "NeuralAlias Ember"})
font.setupOS2(sTypoAscender=900, sTypoDescender=-100, usWinAscent=900, usWinDescent=100)
font.setupPost()
font.font.recalcTimestamp = False
font.font["head"].created = font.font["head"].modified = 3800000000
font.save(Path(__file__).with_name("Ember.ttf"))
