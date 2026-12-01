"""Rebuild the approved two-line wordmark with Python and fontTools."""
from pathlib import Path

from fontTools.fontBuilder import FontBuilder
from fontTools.misc.transform import Transform
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.svgLib.path import parse_path

# Original Facet outlines for the smaller NeuralAlias line.
forms = {
    "N": (640, "M48 0 V700 H155 L464 216 V700 H567 V0 H462 L151 484 V0 Z"),
    "E": (535, "M48 0 V700 H480 L453 609 H156 V423 H422 L397 335 H156 V92 H487 L462 0 Z"),
    "U": (618, "M43 700 H151 V233 Q151 87 304 87 Q454 87 454 233 V700 H560 V226 Q560 -9 304 -9 Q43 -9 43 226 Z"),
    "R": (590, "M48 0 V700 H330 Q529 700 529 509 Q529 360 388 323 L557 0 H431 L276 307 H155 V0 Z "
                "M155 398 H310 Q421 398 421 506 Q421 609 310 609 H155 Z"),
    "A": (633, "M8 0 L248 660 L343 710 H375 L611 0 H496 L443 164 H176 L117 0 Z "
                "M208 255 H414 L317 563 Z"),
    "L": (495, "M48 0 V700 H157 V93 H459 L433 0 Z"),
    "I": (215, "M52 0 V675 L160 710 V0 Z"),
    "S": (559, "M16 89 L80 163 Q149 84 284 84 Q407 84 407 179 Q407 239 316 271 L208 309 "
                "Q40 365 40 507 Q40 708 281 708 Q418 708 514 626 L456 549 Q378 615 279 615 "
                "Q149 615 149 518 Q149 452 251 417 L359 379 Q519 324 519 185 Q519 -9 282 -9 Q116 -9 16 89 Z"),
}

heavy = {
    "S": (600, "M3 74 L91 201 Q167 125 310 125 Q415 125 415 181 Q415 219 333 246 L223 280 "
               "Q44 335 44 490 Q44 710 309 710 Q468 710 576 622 L491 508 Q404 576 316 576 "
               "Q210 576 210 517 Q210 477 298 449 L410 413 Q583 357 583 190 Q583 -9 312 -9 Q128 -9 3 74 Z"),
    "H": (650, "M38 0 V700 H199 V438 H443 V700 H606 V0 H443 V296 H199 V0 Z"),
    "A": (659, "M0 0 L263 665 L390 719 L630 0 H464 L428 134 H201 L147 0 Z M243 263 H390 L326 487 Z"),
    "R": (625, "M39 0 V700 H350 Q585 700 585 499 Q585 350 458 301 L610 0 H431 L298 267 H202 V0 Z "
               "M202 403 H322 Q421 403 421 490 Q421 565 324 565 H202 Z"),
    "P": (621, "M39 0 V700 H342 Q582 700 582 478 Q582 258 321 258 H202 V0 Z "
               "M202 394 H313 Q417 394 417 480 Q417 565 313 565 H202 Z"),
    "E": (554, "M38 0 V700 H531 L488 562 H201 V424 H464 L428 298 H201 V138 H530 L495 0 Z"),
    "N": (659, "M38 0 V700 H181 L452 293 V700 H609 V0 H460 L197 399 V0 Z"),
    "I": (244, "M40 0 V663 L205 708 V0 Z"),
    "G": (650, "M592 614 L491 502 Q431 571 341 571 Q202 571 202 435 V268 Q202 129 342 129 "
               "Q397 129 442 150 V252 H323 L355 378 H600 V64 Q492 -9 326 -9 Q40 -9 40 250 V447 "
               "Q40 710 336 710 Q494 710 592 614 Z"),
}

def draw_line(pen, word, shapes, width_scale, height_scale, left, baseline, slant, tracking):
    x = left
    for letter in word:
        width, outline = shapes[letter]
        parse_path(outline, TransformPen(pen, Transform(width_scale, 0, height_scale * slant, height_scale, x, baseline)))
        x += width * width_scale + tracking
    return x

# Align both lines optically, allowing the main word to rake into the open space on its right.
pen = TTGlyphPen(None)
draw_line(pen, "NEURALALIAS", forms, .44, .433, 35, 521, .075, 34)
end = draw_line(pen, "SHARPENING", heavy, .57, .645, 0, 0, .175, 10)
# The menu loads this one glyph alongside its ordinary text faces.
fb = FontBuilder(1000, isTTF=True)
fb.setupGlyphOrder([".notdef", "wordmark"])
fb.setupCharacterMap({0xE000: "wordmark"})
fb.setupGlyf({".notdef": TTGlyphPen(None).glyph(), "wordmark": pen.glyph()})
fb.setupHorizontalMetrics({".notdef": (400, 0), "wordmark": (round(end + 25), 2)})
fb.setupHorizontalHeader(ascent=900, descent=-100)
fb.setupNameTable({"familyName": "NeuralAlias Sharpening", "styleName": "Regular", "psName": "NeuralAliasSharpening",
                   "fullName": "NeuralAlias Sharpening", "uniqueFontIdentifier": "NeuralAliasSharpening-1"})
fb.setupOS2(sTypoAscender=900, sTypoDescender=-100, usWinAscent=900, usWinDescent=100)
fb.setupPost()
fb.font.recalcTimestamp = False
fb.font["head"].created = fb.font["head"].modified = 3878928000
font_path = Path(__file__).with_name("NeuralAliasSharpening.ttf")
fb.save(font_path)
