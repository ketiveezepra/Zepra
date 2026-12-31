// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file regexp_syntax.cpp
 * @brief Syntax check of regular expression patterns and flags
 */

#include "frontend/regexp_syntax.hpp"
#include "utils/native_stack.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Zepra::Frontend {

namespace {

// ---- Unicode 17 tables --------------------------------------------------------

// Names \p{...} accepts, each list in byte order for the binary search

// Binary properties and their aliases
constexpr std::string_view kBinaryProperties[] = {
    "AHex", "ASCII", "ASCII_Hex_Digit", "Alpha", "Alphabetic", "Any", "Assigned", "Bidi_C",
    "Bidi_Control", "Bidi_M", "Bidi_Mirrored", "CI", "CWCF", "CWCM", "CWKCF", "CWL", "CWT", "CWU",
    "Case_Ignorable", "Cased", "Changes_When_Casefolded", "Changes_When_Casemapped",
    "Changes_When_Lowercased", "Changes_When_NFKC_Casefolded", "Changes_When_Titlecased",
    "Changes_When_Uppercased", "DI", "Dash", "Default_Ignorable_Code_Point", "Dep", "Deprecated",
    "Dia", "Diacritic", "EBase", "EComp", "EMod", "EPres", "Emoji", "Emoji_Component",
    "Emoji_Modifier", "Emoji_Modifier_Base", "Emoji_Presentation", "Ext", "ExtPict",
    "Extended_Pictographic", "Extender", "Gr_Base", "Gr_Ext", "Grapheme_Base", "Grapheme_Extend",
    "Hex", "Hex_Digit", "IDC", "IDS", "IDSB", "IDST", "IDS_Binary_Operator", "IDS_Trinary_Operator",
    "ID_Continue", "ID_Start", "Ideo", "Ideographic", "Join_C", "Join_Control", "LOE",
    "Logical_Order_Exception", "Lower", "Lowercase", "Math", "NChar", "Noncharacter_Code_Point",
    "Pat_Syn", "Pat_WS", "Pattern_Syntax", "Pattern_White_Space", "QMark", "Quotation_Mark", "RI",
    "Radical", "Regional_Indicator", "SD", "STerm", "Sentence_Terminal", "Soft_Dotted", "Term",
    "Terminal_Punctuation", "UIdeo", "Unified_Ideograph", "Upper", "Uppercase", "VS",
    "Variation_Selector", "White_Space", "XIDC", "XIDS", "XID_Continue", "XID_Start", "space",
};

// Properties of strings, only with the v flag
constexpr std::string_view kStringProperties[] = {
    "Basic_Emoji", "Emoji_Keycap_Sequence", "RGI_Emoji", "RGI_Emoji_Flag_Sequence",
    "RGI_Emoji_Modifier_Sequence", "RGI_Emoji_Tag_Sequence", "RGI_Emoji_ZWJ_Sequence",
};

constexpr std::string_view kGeneralCategories[] = {
    "C", "Cased_Letter", "Cc", "Cf", "Close_Punctuation", "Cn", "Co", "Combining_Mark",
    "Connector_Punctuation", "Control", "Cs", "Currency_Symbol", "Dash_Punctuation",
    "Decimal_Number", "Enclosing_Mark", "Final_Punctuation", "Format", "Initial_Punctuation", "L",
    "LC", "Letter", "Letter_Number", "Line_Separator", "Ll", "Lm", "Lo", "Lowercase_Letter", "Lt",
    "Lu", "M", "Mark", "Math_Symbol", "Mc", "Me", "Mn", "Modifier_Letter", "Modifier_Symbol", "N",
    "Nd", "Nl", "No", "Nonspacing_Mark", "Number", "Open_Punctuation", "Other", "Other_Letter",
    "Other_Number", "Other_Punctuation", "Other_Symbol", "P", "Paragraph_Separator", "Pc", "Pd",
    "Pe", "Pf", "Pi", "Po", "Private_Use", "Ps", "Punctuation", "S", "Sc", "Separator", "Sk", "Sm",
    "So", "Space_Separator", "Spacing_Mark", "Surrogate", "Symbol", "Titlecase_Letter",
    "Unassigned", "Uppercase_Letter", "Z", "Zl", "Zp", "Zs", "cntrl", "digit", "punct",
};

// Values of Script and Script_Extensions
constexpr std::string_view kScripts[] = {
    "Adlam", "Adlm", "Aghb", "Ahom", "Anatolian_Hieroglyphs", "Arab", "Arabic", "Armenian", "Armi",
    "Armn", "Avestan", "Avst", "Bali", "Balinese", "Bamu", "Bamum", "Bass", "Bassa_Vah", "Batak",
    "Batk", "Beng", "Bengali", "Berf", "Beria_Erfe", "Bhaiksuki", "Bhks", "Bopo", "Bopomofo",
    "Brah", "Brahmi", "Brai", "Braille", "Bugi", "Buginese", "Buhd", "Buhid", "Cakm",
    "Canadian_Aboriginal", "Cans", "Cari", "Carian", "Caucasian_Albanian", "Chakma", "Cham", "Cher",
    "Cherokee", "Chorasmian", "Chrs", "Common", "Copt", "Coptic", "Cpmn", "Cprt", "Cuneiform",
    "Cypriot", "Cypro_Minoan", "Cyrillic", "Cyrl", "Deseret", "Deva", "Devanagari", "Diak",
    "Dives_Akuru", "Dogr", "Dogra", "Dsrt", "Dupl", "Duployan", "Egyp", "Egyptian_Hieroglyphs",
    "Elba", "Elbasan", "Elym", "Elymaic", "Ethi", "Ethiopic", "Gara", "Garay", "Geor", "Georgian",
    "Glag", "Glagolitic", "Gong", "Gonm", "Goth", "Gothic", "Gran", "Grantha", "Greek", "Grek",
    "Gujarati", "Gujr", "Gukh", "Gunjala_Gondi", "Gurmukhi", "Guru", "Gurung_Khema", "Han", "Hang",
    "Hangul", "Hani", "Hanifi_Rohingya", "Hano", "Hanunoo", "Hatr", "Hatran", "Hebr", "Hebrew",
    "Hira", "Hiragana", "Hluw", "Hmng", "Hmnp", "Hung", "Imperial_Aramaic", "Inherited",
    "Inscriptional_Pahlavi", "Inscriptional_Parthian", "Ital", "Java", "Javanese", "Kaithi", "Kali",
    "Kana", "Kannada", "Katakana", "Kawi", "Kayah_Li", "Khar", "Kharoshthi", "Khitan_Small_Script",
    "Khmer", "Khmr", "Khoj", "Khojki", "Khudawadi", "Kirat_Rai", "Kits", "Knda", "Krai", "Kthi",
    "Lana", "Lao", "Laoo", "Latin", "Latn", "Lepc", "Lepcha", "Limb", "Limbu", "Lina", "Linb",
    "Linear_A", "Linear_B", "Lisu", "Lyci", "Lycian", "Lydi", "Lydian", "Mahajani", "Mahj", "Maka",
    "Makasar", "Malayalam", "Mand", "Mandaic", "Mani", "Manichaean", "Marc", "Marchen",
    "Masaram_Gondi", "Medefaidrin", "Medf", "Meetei_Mayek", "Mend", "Mende_Kikakui", "Merc", "Mero",
    "Meroitic_Cursive", "Meroitic_Hieroglyphs", "Miao", "Mlym", "Modi", "Mong", "Mongolian", "Mro",
    "Mroo", "Mtei", "Mult", "Multani", "Myanmar", "Mymr", "Nabataean", "Nag_Mundari", "Nagm",
    "Nand", "Nandinagari", "Narb", "Nbat", "New_Tai_Lue", "Newa", "Nko", "Nkoo", "Nshu", "Nushu",
    "Nyiakeng_Puachue_Hmong", "Ogam", "Ogham", "Ol_Chiki", "Ol_Onal", "Olck", "Old_Hungarian",
    "Old_Italic", "Old_North_Arabian", "Old_Permic", "Old_Persian", "Old_Sogdian",
    "Old_South_Arabian", "Old_Turkic", "Old_Uyghur", "Onao", "Oriya", "Orkh", "Orya", "Osage",
    "Osge", "Osma", "Osmanya", "Ougr", "Pahawh_Hmong", "Palm", "Palmyrene", "Pau_Cin_Hau", "Pauc",
    "Perm", "Phag", "Phags_Pa", "Phli", "Phlp", "Phnx", "Phoenician", "Plrd", "Prti",
    "Psalter_Pahlavi", "Qaac", "Qaai", "Rejang", "Rjng", "Rohg", "Runic", "Runr", "Samaritan",
    "Samr", "Sarb", "Saur", "Saurashtra", "Sgnw", "Sharada", "Shavian", "Shaw", "Shrd", "Sidd",
    "Siddham", "Sidetic", "Sidt", "SignWriting", "Sind", "Sinh", "Sinhala", "Sogd", "Sogdian",
    "Sogo", "Sora", "Sora_Sompeng", "Soyo", "Soyombo", "Sund", "Sundanese", "Sunu", "Sunuwar",
    "Sylo", "Syloti_Nagri", "Syrc", "Syriac", "Tagalog", "Tagb", "Tagbanwa", "Tai_Le", "Tai_Tham",
    "Tai_Viet", "Tai_Yo", "Takr", "Takri", "Tale", "Talu", "Tamil", "Taml", "Tang", "Tangsa",
    "Tangut", "Tavt", "Tayo", "Telu", "Telugu", "Tfng", "Tglg", "Thaa", "Thaana", "Thai", "Tibetan",
    "Tibt", "Tifinagh", "Tirh", "Tirhuta", "Tnsa", "Todhri", "Todr", "Tolong_Siki", "Tols", "Toto",
    "Tulu_Tigalari", "Tutg", "Ugar", "Ugaritic", "Unknown", "Vai", "Vaii", "Vith", "Vithkuqi",
    "Wancho", "Wara", "Warang_Citi", "Wcho", "Xpeo", "Xsux", "Yezi", "Yezidi", "Yi", "Yiii",
    "Zanabazar_Square", "Zanb", "Zinh", "Zyyy", "Zzzz",
};

// Code points of ID_Start from U+0080 on: pairs of the gap since the last
// range and the range's length
constexpr uint32_t kIdStart[] = {
    42, 1, 10, 1, 4, 1, 5, 23, 1, 31, 1, 458, 4, 12, 14, 5, 7, 1, 1, 1, 129, 5, 1, 2, 2, 4, 1, 1, 6,
    1, 1, 3, 1, 1, 1, 20, 1, 83, 1, 139, 8, 166, 1, 38, 2, 1, 6, 41, 71, 27, 4, 4, 45, 43, 35, 2, 1,
    99, 1, 1, 15, 2, 7, 2, 10, 3, 2, 1, 16, 1, 1, 30, 29, 89, 11, 1, 24, 33, 9, 2, 4, 1, 5, 22, 4,
    1, 9, 1, 3, 1, 23, 25, 7, 11, 5, 24, 1, 7, 16, 42, 58, 54, 3, 1, 18, 1, 7, 10, 15, 16, 4, 8, 2,
    2, 2, 22, 1, 7, 1, 1, 3, 4, 3, 1, 16, 1, 13, 2, 1, 3, 14, 2, 10, 1, 8, 6, 4, 2, 2, 22, 1, 7, 1,
    2, 1, 2, 1, 2, 31, 4, 1, 1, 19, 3, 16, 9, 1, 3, 1, 22, 1, 7, 1, 2, 1, 5, 3, 1, 18, 1, 15, 2, 23,
    1, 11, 8, 2, 2, 2, 22, 1, 7, 1, 2, 1, 5, 3, 1, 30, 2, 1, 3, 15, 1, 17, 1, 1, 6, 3, 3, 1, 4, 3,
    2, 1, 1, 1, 2, 3, 2, 3, 3, 3, 12, 22, 1, 52, 8, 1, 3, 1, 23, 1, 16, 3, 1, 26, 3, 1, 2, 2, 2, 30,
    1, 4, 8, 1, 3, 1, 23, 1, 10, 1, 5, 3, 1, 30, 3, 1, 2, 15, 2, 17, 9, 1, 3, 1, 41, 2, 1, 16, 1, 5,
    3, 8, 3, 24, 6, 5, 18, 3, 24, 1, 9, 1, 1, 2, 7, 58, 48, 1, 2, 12, 7, 58, 2, 1, 1, 1, 5, 1, 24,
    1, 1, 1, 10, 1, 2, 9, 1, 2, 5, 1, 1, 21, 4, 32, 1, 63, 8, 1, 36, 27, 5, 115, 43, 20, 1, 16, 6,
    4, 4, 3, 1, 3, 2, 7, 3, 4, 13, 12, 1, 17, 38, 1, 1, 5, 1, 2, 43, 1, 333, 1, 4, 2, 7, 1, 1, 1, 4,
    2, 41, 1, 4, 2, 33, 1, 4, 2, 7, 1, 1, 1, 4, 2, 15, 1, 57, 1, 4, 2, 67, 37, 16, 16, 86, 2, 6, 3,
    620, 2, 17, 1, 26, 5, 75, 3, 11, 7, 18, 13, 19, 14, 18, 14, 13, 1, 3, 15, 52, 35, 1, 4, 1, 67,
    89, 7, 41, 1, 1, 5, 70, 10, 31, 49, 30, 2, 5, 11, 44, 4, 26, 54, 23, 9, 53, 82, 1, 93, 47, 17,
    8, 54, 30, 13, 2, 10, 44, 26, 36, 41, 3, 10, 36, 2, 11, 5, 43, 2, 3, 41, 4, 1, 6, 1, 2, 3, 1, 5,
    192, 64, 278, 2, 6, 2, 38, 2, 6, 2, 8, 1, 1, 1, 1, 1, 1, 1, 31, 2, 53, 1, 7, 1, 1, 3, 3, 1, 7,
    3, 4, 2, 6, 4, 13, 5, 3, 1, 7, 116, 1, 13, 1, 16, 13, 101, 1, 4, 1, 2, 10, 1, 1, 2, 6, 6, 1, 1,
    1, 1, 1, 1, 16, 2, 4, 5, 5, 4, 1, 17, 41, 2679, 229, 6, 4, 3, 2, 12, 38, 1, 1, 5, 1, 2, 56, 7,
    1, 16, 23, 9, 7, 1, 7, 1, 7, 1, 7, 1, 7, 1, 7, 1, 7, 1, 7, 550, 3, 25, 9, 7, 5, 2, 5, 4, 86, 4,
    5, 1, 90, 1, 4, 5, 43, 1, 94, 17, 32, 48, 16, 512, 6592, 64, 22157, 67, 46, 2, 269, 3, 16, 10,
    2, 20, 47, 16, 31, 2, 80, 39, 9, 2, 103, 2, 82, 20, 17, 1, 3, 1, 4, 1, 23, 29, 52, 14, 50, 62,
    6, 3, 1, 1, 2, 11, 28, 10, 23, 25, 29, 7, 47, 28, 1, 16, 5, 1, 10, 10, 5, 1, 41, 23, 3, 1, 8,
    20, 23, 3, 1, 3, 50, 1, 1, 3, 2, 2, 5, 2, 1, 1, 1, 24, 3, 2, 11, 7, 3, 12, 6, 2, 6, 2, 6, 9, 7,
    1, 7, 1, 43, 1, 14, 6, 115, 29, 11172, 12, 23, 4, 49, 8452, 366, 2, 106, 38, 7, 12, 5, 5, 1, 1,
    10, 1, 13, 1, 5, 1, 1, 1, 2, 1, 2, 1, 108, 33, 363, 18, 64, 2, 54, 40, 12, 116, 5, 1, 135, 36,
    26, 6, 26, 11, 89, 3, 6, 2, 6, 2, 6, 2, 3, 35, 12, 1, 26, 1, 19, 1, 2, 1, 15, 2, 14, 34, 123,
    69, 53, 267, 29, 3, 49, 47, 32, 13, 30, 5, 38, 10, 30, 2, 36, 4, 8, 1, 5, 42, 158, 18, 36, 4,
    36, 4, 40, 8, 52, 12, 11, 1, 15, 1, 7, 1, 2, 1, 11, 1, 15, 1, 7, 1, 2, 3, 52, 12, 311, 9, 22,
    10, 8, 24, 6, 1, 42, 1, 9, 69, 6, 2, 1, 1, 44, 1, 2, 3, 1, 2, 23, 10, 23, 9, 31, 65, 19, 1, 2,
    10, 22, 10, 26, 6, 26, 38, 56, 6, 2, 64, 1, 15, 4, 1, 3, 1, 29, 42, 29, 3, 29, 35, 8, 1, 28, 27,
    54, 10, 22, 10, 19, 13, 18, 110, 73, 55, 51, 13, 51, 13, 36, 38, 28, 9, 23, 250, 42, 6, 2, 16,
    6, 56, 29, 10, 1, 8, 22, 42, 18, 46, 21, 27, 23, 12, 53, 57, 2, 2, 1, 13, 45, 32, 25, 26, 36,
    29, 1, 2, 1, 8, 35, 3, 1, 12, 48, 14, 4, 21, 1, 1, 1, 35, 18, 1, 25, 19, 2, 63, 7, 1, 1, 1, 4,
    1, 15, 1, 10, 7, 47, 38, 8, 2, 2, 2, 22, 1, 7, 1, 2, 1, 5, 3, 1, 18, 1, 12, 5, 30, 10, 1, 1, 2,
    1, 1, 38, 1, 1, 25, 1, 1, 1, 44, 53, 18, 4, 20, 3, 30, 48, 20, 2, 1, 1, 184, 47, 41, 4, 36, 48,
    20, 1, 59, 43, 13, 1, 71, 27, 37, 7, 185, 44, 116, 64, 31, 8, 2, 1, 2, 8, 1, 2, 1, 24, 15, 1, 1,
    1, 94, 8, 2, 39, 16, 1, 1, 1, 28, 1, 10, 40, 7, 1, 21, 1, 11, 46, 19, 1, 18, 73, 199, 33, 31, 9,
    1, 37, 17, 1, 49, 30, 112, 7, 1, 2, 1, 38, 21, 1, 25, 6, 1, 2, 1, 32, 14, 1, 23, 44, 260, 19,
    15, 1, 1, 13, 1, 34, 124, 1, 79, 922, 102, 111, 17, 196, 2636, 97, 15, 1072, 17, 6, 25, 3995, 5,
    583, 6841, 30, 1762, 569, 7, 31, 17, 79, 17, 30, 18, 48, 16, 4, 31, 21, 5, 19, 432, 45, 211, 64,
    32, 25, 2, 25, 44, 75, 5, 1, 66, 13, 64, 2, 1, 1, 14, 5, 9, 7382, 41, 32, 97, 115, 8701, 4, 1,
    7, 1, 2, 1, 291, 15, 1, 29, 3, 2, 1, 14, 4, 8, 396, 2308, 107, 5, 13, 3, 9, 7, 10, 5990, 85, 1,
    71, 1, 2, 2, 1, 2, 2, 2, 4, 1, 12, 1, 1, 1, 7, 1, 65, 1, 4, 2, 8, 1, 7, 1, 28, 1, 4, 1, 5, 1, 1,
    3, 7, 1, 340, 2, 25, 1, 25, 1, 31, 1, 25, 1, 31, 1, 25, 1, 31, 1, 25, 1, 31, 1, 25, 1, 8, 1844,
    31, 6, 6, 261, 62, 146, 45, 10, 7, 16, 1, 321, 30, 18, 44, 484, 28, 228, 30, 2, 1, 207, 31, 1,
    3, 1, 2, 1, 7, 2, 5, 9, 2, 224, 7, 1, 4, 1, 2, 1, 15, 1, 197, 59, 68, 7, 1, 1204, 4, 1, 27, 1,
    2, 1, 1, 2, 1, 1, 10, 1, 4, 1, 1, 1, 1, 6, 1, 4, 1, 1, 1, 1, 1, 1, 3, 1, 2, 1, 1, 2, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 2, 1, 1, 2, 4, 1, 7, 1, 4, 1, 4, 1, 1, 1, 10, 1, 17, 5, 3, 1, 5, 1, 17, 4420,
    42720, 32, 4382, 2, 5774, 2, 7473, 15, 622, 2466, 542, 1506, 4939, 5, 8490,
};

// Those of ID_Continue that are not in ID_Start
constexpr uint32_t kIdContinueOnly[] = {
    55, 1, 584, 112, 23, 1, 251, 5, 265, 45, 1, 1, 1, 2, 1, 2, 1, 1, 72, 11, 48, 31, 6, 1, 101, 7,
    2, 6, 2, 2, 1, 4, 2, 10, 23, 1, 30, 27, 91, 11, 15, 10, 33, 9, 9, 1, 24, 4, 1, 9, 1, 3, 1, 5,
    43, 3, 59, 9, 42, 24, 1, 33, 54, 3, 1, 18, 1, 7, 10, 2, 2, 10, 17, 3, 56, 1, 1, 7, 2, 2, 2, 3,
    9, 1, 10, 2, 2, 10, 14, 1, 2, 3, 56, 1, 1, 5, 4, 2, 2, 3, 3, 1, 20, 12, 3, 1, 11, 3, 56, 1, 1,
    8, 1, 3, 1, 3, 20, 2, 2, 10, 10, 6, 1, 3, 56, 1, 1, 7, 2, 2, 2, 3, 7, 3, 10, 2, 2, 10, 18, 1,
    59, 5, 3, 3, 1, 4, 9, 1, 14, 10, 16, 5, 55, 1, 1, 7, 1, 3, 1, 4, 7, 2, 11, 2, 2, 10, 17, 3, 56,
    1, 1, 7, 1, 3, 1, 4, 7, 2, 11, 2, 2, 10, 3, 1, 12, 4, 55, 2, 1, 7, 1, 3, 1, 4, 9, 1, 10, 2, 2,
    10, 17, 3, 70, 1, 4, 6, 1, 1, 1, 8, 6, 10, 2, 2, 61, 1, 2, 7, 12, 8, 1, 10, 87, 1, 2, 9, 11, 7,
    1, 10, 62, 2, 6, 10, 11, 1, 1, 1, 1, 1, 4, 2, 49, 20, 1, 2, 5, 11, 1, 36, 9, 1, 100, 20, 1, 10,
    12, 4, 4, 3, 1, 3, 2, 7, 3, 4, 13, 12, 1, 15, 703, 3, 9, 9, 928, 4, 28, 3, 29, 2, 30, 2, 64, 32,
    9, 1, 2, 10, 33, 3, 1, 11, 143, 1, 118, 12, 4, 12, 10, 10, 128, 11, 60, 5, 57, 10, 1, 29, 2, 11,
    6, 10, 22, 14, 1, 31, 2, 12, 20, 5, 47, 17, 11, 10, 17, 9, 12, 3, 30, 13, 2, 10, 44, 14, 48, 20,
    8, 10, 6, 10, 118, 3, 1, 21, 4, 1, 6, 1, 2, 3, 198, 64, 524, 2, 49, 2, 19, 1, 123, 13, 4, 1, 3,
    12, 3070, 3, 141, 1, 96, 32, 554, 6, 105, 2, 96, 1, 29988, 10, 69, 1, 4, 10, 32, 2, 80, 2, 272,
    1, 3, 1, 4, 1, 23, 5, 4, 1, 83, 2, 50, 18, 10, 10, 6, 18, 13, 11, 28, 8, 25, 13, 44, 4, 47, 14,
    15, 10, 11, 1, 10, 10, 47, 14, 12, 1, 8, 2, 2, 10, 33, 3, 50, 1, 1, 3, 2, 2, 5, 2, 1, 1, 41, 5,
    5, 2, 236, 8, 1, 2, 2, 10, 20260, 1, 737, 16, 16, 16, 3, 2, 24, 3, 192, 10, 37, 1, 37, 1, 663,
    1, 226, 1, 149, 5, 293, 10, 1367, 3, 1, 2, 5, 4, 40, 3, 4, 1, 165, 2, 573, 4, 8, 10, 6, 10, 31,
    5, 317, 2, 77, 6, 70, 11, 49, 4, 122, 3, 53, 15, 31, 11, 2, 2, 10, 4, 45, 11, 7, 1, 45, 10, 6,
    3, 36, 14, 1, 10, 5, 2, 44, 1, 12, 3, 48, 14, 8, 4, 1, 12, 82, 12, 6, 1, 2, 1, 157, 12, 5, 10,
    6, 4, 55, 2, 1, 7, 2, 2, 2, 3, 9, 1, 10, 2, 2, 7, 3, 5, 67, 9, 1, 1, 2, 1, 1, 4, 1, 5, 1, 1, 14,
    2, 82, 18, 9, 10, 4, 1, 81, 20, 12, 10, 213, 7, 2, 9, 27, 2, 82, 17, 15, 10, 81, 13, 8, 10, 6,
    20, 57, 15, 4, 10, 242, 15, 165, 10, 70, 6, 1, 2, 2, 4, 1, 1, 1, 2, 12, 10, 119, 7, 2, 7, 3, 1,
    28, 10, 40, 7, 1, 4, 8, 1, 9, 11, 46, 16, 198, 8, 136, 10, 53, 8, 1, 8, 16, 10, 56, 22, 1, 14,
    122, 6, 3, 1, 1, 2, 1, 7, 1, 1, 8, 10, 48, 5, 1, 2, 1, 5, 8, 10, 54, 10, 265, 4, 9, 2, 1, 1, 48,
    7, 3, 5, 13, 11, 5349, 1, 6, 15, 11464, 28, 2342, 10, 86, 10, 38, 5, 59, 7, 25, 10, 534, 10,
    469, 1, 1, 55, 7, 4, 81, 1, 11, 2, 19627, 2, 4177, 10, 518, 46, 2, 23, 542, 5, 3, 6, 8, 8, 2, 7,
    30, 4, 148, 3, 1417, 50, 512, 55, 4, 50, 8, 1, 14, 1, 22, 5, 1, 15, 1360, 7, 1, 17, 2, 7, 1, 2,
    1, 5, 100, 1, 160, 7, 9, 10, 356, 1, 61, 14, 498, 14, 244, 2, 1, 10, 232, 1, 2, 1, 7, 2, 5, 1,
    474, 7, 109, 7, 5, 10, 4758, 10, 787718, 240,
};

static_assert(std::is_sorted(std::begin(kBinaryProperties), std::end(kBinaryProperties)) &&
              std::is_sorted(std::begin(kStringProperties), std::end(kStringProperties)) &&
              std::is_sorted(std::begin(kGeneralCategories), std::end(kGeneralCategories)) &&
              std::is_sorted(std::begin(kScripts), std::end(kScripts)));

template <size_t N>
bool contains(const std::string_view (&list)[N], std::string_view name) {
    return std::binary_search(std::begin(list), std::end(list), name);
}

template <size_t N>
bool inRanges(const uint32_t (&ranges)[N], uint32_t c) {
    uint32_t at = 0x80;
    for (size_t i = 0; i < N; i += 2) {
        at += ranges[i];
        if (c < at) return false;
        at += ranges[i + 1];
        if (c < at) return true;
    }
    return false;
}

// ---- characters ---------------------------------------------------------------

constexpr uint32_t kNone = 0xFFFFFFFF;

bool isDigit(int c) { return c >= '0' && c <= '9'; }
bool isLetter(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isLead(uint32_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool isTrail(uint32_t c) { return c >= 0xDC00 && c <= 0xDFFF; }
uint32_t joinSurrogates(uint32_t lead, uint32_t trail) {
    return 0x10000 + ((lead - 0xD800) << 10) + (trail - 0xDC00);
}

int hexValue(int c) {
    if (isDigit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool isOneOf(int c, std::string_view set) {
    return c > 0 && set.find(static_cast<char>(c)) != std::string_view::npos;
}

bool isSyntaxCharacter(int c) { return isOneOf(c, "^$\\.*+?()[]{}|"); }

bool isNameStart(uint32_t c) {
    if (c < 0x80) return isLetter(static_cast<int>(c)) || c == '$' || c == '_';
    return inRanges(kIdStart, c);
}

bool isNamePart(uint32_t c) {
    if (c < 0x80) return isNameStart(c) || isDigit(static_cast<int>(c));
    return c == 0x200C || c == 0x200D || inRanges(kIdStart, c) || inRanges(kIdContinueOnly, c);
}

void appendUtf8(std::string& out, uint32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

// ---- the pattern --------------------------------------------------------------

/**
 * One pass over the pattern. Groups are kept on a list rather than the native
 * stack; only the nested classes of the v flag recurse. Each parse function
 * returns false once error_ is set.
 */
class PatternValidator {
public:
    PatternValidator(std::string_view pattern, bool unicode, bool unicodeSets)
        : text_(pattern), unicode_(unicode || unicodeSets), sets_(unicodeSets) {}

    // The error's description, nullptr when the pattern is valid
    const char* run() {
        if (!parsePattern()) return error_;
        if (tooDeep_) return nullptr;
        if (maxBackreference_ > groupCount_ && unicode_) return "Invalid escape";
        // Without u or v, \k is an ordinary escape until a group has a name
        if (unicode_ || hasNamedGroup_) {
            if (incompleteReference_) return "Invalid named reference";
            for (const std::string& name : references_) {
                if (named_.find(name) == named_.end()) return "Invalid named capture referenced";
            }
        }
        return nullptr;
    }

private:
    // A `(` still open: where it began, and where its current alternative did
    struct Group {
        bool quantifiable;
        size_t start;
        size_t alternative;
    };

    // What a class atom is: one character, or a set (`value` is then kNone)
    struct Atom {
        uint32_t value = kNone;
        bool strings = false;  // may match other than exactly one character
    };

    bool fail(const char* message) {
        error_ = message;
        return false;
    }

    int peek(size_t ahead = 0) const {
        return at_ + ahead < text_.size() ? static_cast<unsigned char>(text_[at_ + ahead]) : -1;
    }
    bool eat(char c) {
        if (peek() != static_cast<unsigned char>(c)) return false;
        ++at_;
        return true;
    }
    bool eat(std::string_view s) {
        if (text_.substr(at_, s.size()) != s) return false;
        at_ += s.size();
        return true;
    }

    // The code point at `at` and its byte length. A byte that is not part of a
    // UTF-8 sequence stands for itself.
    uint32_t decode(size_t at, size_t& length) const {
        const auto byte = [&](size_t i) -> uint32_t {
            return at + i < text_.size() ? static_cast<unsigned char>(text_[at + i]) : 0;
        };
        const auto tail = [&](size_t i) { return (byte(i) & 0xC0) == 0x80; };
        const uint32_t b = byte(0);
        length = 1;
        if (b < 0xC0) return b;
        if (b < 0xE0 && tail(1)) {
            length = 2;
            return ((b & 0x1F) << 6) | (byte(1) & 0x3F);
        }
        if (b >= 0xE0 && b < 0xF0 && tail(1) && tail(2)) {
            length = 3;
            return ((b & 0x0F) << 12) | ((byte(1) & 0x3F) << 6) | (byte(2) & 0x3F);
        }
        if (b >= 0xF0 && tail(1) && tail(2) && tail(3)) {
            length = 4;
            return ((b & 0x07) << 18) | ((byte(1) & 0x3F) << 12) | ((byte(2) & 0x3F) << 6) |
                   (byte(3) & 0x3F);
        }
        return b;
    }

    // The next source character as a code point
    uint32_t nextCodePoint() {
        size_t length;
        uint32_t c = decode(at_, length);
        at_ += length;
        if (isLead(c)) {
            const uint32_t trail = decode(at_, length);
            if (isTrail(trail)) {
                at_ += length;
                c = joinSurrogates(c, trail);
            }
        }
        return c;
    }

    // The next pattern character: a code point with u or v, otherwise a UTF-16
    // code unit, so that a character beyond U+FFFF is read as two
    uint32_t nextCharacter() {
        if (unicode_) return nextCodePoint();
        size_t length;
        const uint32_t c = decode(at_, length);
        if (c < 0x10000) {
            at_ += length;
            return c;
        }
        if (!secondHalf_) {
            secondHalf_ = true;
            return 0xD800 + ((c - 0x10000) >> 10);
        }
        secondHalf_ = false;
        at_ += length;
        return 0xDC00 + ((c - 0x10000) & 0x3FF);
    }

    bool parsePattern() {
        while (at_ < text_.size()) {
            const int c = peek();
            bool quantifiable = true;
            switch (c) {
                case '|':
                    ++at_;
                    (groups_.empty() ? alternative_ : groups_.back().alternative) = at_;
                    continue;
                case '^':
                case '$':
                    ++at_;
                    quantifiable = false;
                    break;
                case '(':
                    if (!openGroup()) return false;
                    continue;
                case ')':
                    if (groups_.empty()) return fail("Unmatched ')'");
                    ++at_;
                    quantifiable = closeGroup();
                    break;
                case '[':
                    ++at_;
                    if (sets_) {
                        bool strings = false;
                        if (!parseSetClass(strings)) return false;
                    } else if (!parseClass()) {
                        return false;
                    }
                    break;
                case '\\':
                    if (peek(1) == 'b' || peek(1) == 'B') {
                        at_ += 2;
                        quantifiable = false;
                    } else {
                        ++at_;
                        if (!parseAtomEscape()) return false;
                    }
                    break;
                case '*':
                case '+':
                case '?':
                    return fail("Nothing to repeat");
                case '{': {
                    bool ordered;
                    if (unicode_ || eatBraces(ordered)) return fail("Nothing to repeat");
                    ++at_;
                    break;
                }
                case ']':
                case '}':
                    if (unicode_) return fail("Lone quantifier brackets");
                    ++at_;
                    break;
                default:
                    ++at_;  // each byte of a longer UTF-8 sequence comes here
                    break;
            }
            if (!parseQuantifier(quantifiable)) return false;
        }
        if (!groups_.empty()) return fail("Unterminated group");
        return true;
    }

    // `{n}`, `{n,}` or `{n,m}`; at_ stays when there is none
    bool eatBraces(bool& ordered) {
        const size_t start = at_;
        ++at_;
        const std::string_view low = eatDigits();
        ordered = true;
        if (!low.empty()) {
            if (eat(',')) {
                const std::string_view high = eatDigits();
                // By length, then by digit: any size of number is allowed
                ordered = high.data() == nullptr || low.size() < high.size() ||
                          (low.size() == high.size() && low <= high);
            }
            if (eat('}')) return true;
        }
        at_ = start;
        return false;
    }

    // Digits without their leading zeros (but one digit stays); no data when absent
    std::string_view eatDigits() {
        size_t start = at_;
        while (isDigit(peek())) ++at_;
        if (at_ == start) return {};
        while (start + 1 < at_ && text_[start] == '0') ++start;
        return text_.substr(start, at_ - start);
    }

    bool parseQuantifier(bool quantifiable) {
        const int c = peek();
        if (c == '{') {
            bool ordered;
            if (!eatBraces(ordered)) {
                return unicode_ ? fail("Incomplete quantifier") : true;
            }
            if (!quantifiable) return fail("Nothing to repeat");
            if (!ordered) return fail("numbers out of order in {} quantifier");
        } else if (c == '*' || c == '+' || c == '?') {
            if (!quantifiable) return fail("Nothing to repeat");
            ++at_;
        } else {
            return true;
        }
        eat('?');
        return true;
    }

    // ---- groups ----

    bool openGroup() {
        const size_t start = at_++;  // (
        bool quantifiable = true;
        if (!eat('?')) {
            ++groupCount_;
        } else if (eat('=') || eat('!')) {
            quantifiable = !unicode_;  // Annex B: a lookahead can be repeated
        } else if (eat("<=") || eat("<!")) {
            quantifiable = false;
        } else if (eat('<')) {
            ++groupCount_;
            hasNamedGroup_ = true;
            std::string name;
            if (!eatGroupName(name)) return fail("Invalid capture group name");
            const auto [last, isNew] = named_.try_emplace(std::move(name), start);
            if (!isNew) {
                if (sharesMatch(last->second)) return fail("Duplicate capture group name");
                last->second = start;
            }
        } else if (!eat(':') && !eatModifiers()) {
            return fail("Invalid group");
        }
        // (the group's own name began outside it, so it takes part whichever
        // alternative matches)
        groups_.push_back({quantifiable, start + 1, start + 1});
        return true;
    }

    // Whether the group that began at `position` can take part in one match
    // with what comes here: no `|` lies between them in the innermost group
    // that holds both. Groups of one name may be in different alternatives;
    // the last one stands for all before it, as they were compared with it.
    bool sharesMatch(size_t position) const {
        const auto inner = std::upper_bound(groups_.begin(), groups_.end(), position,
                                            [](size_t at, const Group& group) { return at < group.start; });
        return position >= (inner == groups_.begin() ? alternative_ : std::prev(inner)->alternative);
    }

    // True when a quantifier may follow
    bool closeGroup() {
        const bool quantifiable = groups_.back().quantifiable;
        groups_.pop_back();
        return quantifiable;
    }

    // `ims-ims:`: each letter once, and at least one
    bool eatModifiers() {
        std::string_view seen;
        const size_t start = at_;
        bool removing = false;
        for (;; ++at_) {
            const int c = peek();
            seen = text_.substr(start, at_ - start);
            if (c == ':') break;
            if (c == '-') {
                if (removing) return false;
                removing = true;
            } else if (!isOneOf(c, "ims") || isOneOf(c, seen)) {
                return false;
            }
        }
        ++at_;
        return !seen.empty() && seen != "-";
    }

    // The name after `<` and its `>`
    bool eatGroupName(std::string& name) {
        while (at_ < text_.size() && peek() != '>') {
            uint32_t c;
            if (eat('\\')) {
                // Escapes in a name have the u flag's meaning in every pattern
                if (!eat('u') || !eatUnicodeEscape(true, c)) return false;
            } else {
                c = nextCodePoint();
            }
            if (name.empty() ? !isNameStart(c) : !isNamePart(c)) return false;
            appendUtf8(name, c);
        }
        return eat('>') && !name.empty();
    }

    // ---- escapes ----

    // Exactly `count` hex digits; at_ stays when they are not there
    bool eatHex(int count, uint32_t& value) {
        value = 0;
        for (int i = 0; i < count; ++i) {
            const int digit = hexValue(peek(i));
            if (digit < 0) return false;
            value = value * 16 + static_cast<uint32_t>(digit);
        }
        at_ += count;
        return true;
    }

    // After `\u`; at_ stays when this is no escape
    bool eatUnicodeEscape(bool unicode, uint32_t& value) {
        const size_t start = at_;
        if (eatHex(4, value)) {
            uint32_t trail;
            if (unicode && isLead(value)) {
                const size_t end = at_;
                if (eat("\\u") && eatHex(4, trail) && isTrail(trail)) {
                    value = joinSurrogates(value, trail);
                } else {
                    at_ = end;
                }
            }
            return true;
        }
        if (!unicode || !eat('{')) return false;
        value = 0;
        const size_t digits = at_;
        for (int digit; (digit = hexValue(peek())) >= 0; ++at_) {
            value = value * 16 + static_cast<uint32_t>(digit);
            if (value > 0x10FFFF) break;
        }
        if (at_ > digits && eat('}')) return true;
        at_ = start;
        return false;
    }

    // After a `\` outside a class, other than \b and \B
    bool parseAtomEscape() {
        const int c = peek();
        if (c >= '1' && c <= '9') {
            // Without u or v this may also be an octal escape or just the digit:
            // valid whatever the number of groups
            uint32_t reference = 0;
            for (; isDigit(peek()); ++at_) {
                if (reference < 100000000) reference = reference * 10 + static_cast<uint32_t>(peek() - '0');
            }
            maxBackreference_ = std::max(maxBackreference_, reference);
            return true;
        }
        if (c == 'k') {
            ++at_;
            const size_t start = at_;
            std::string name;
            if (eat('<') && eatGroupName(name)) {
                references_.push_back(std::move(name));
            } else {
                at_ = start;
                incompleteReference_ = true;
            }
            return true;
        }
        if (c >= 0x80 && !unicode_) {
            ++at_;
            return true;
        }
        Atom atom;
        return parseCharacterEscape(atom, false);
    }

    // After a `\`: CharacterClassEscape or CharacterEscape
    bool parseCharacterEscape(Atom& atom, bool inClass) {
        const int c = peek();
        if (c < 0) return fail("\\ at end of pattern");
        if (c >= 0x80) {
            if (unicode_) return fail("Invalid escape");
            atom.value = nextCharacter();
            return true;
        }
        ++at_;
        atom.value = static_cast<uint32_t>(c);
        switch (c) {
            case 'd': case 'D': case 's': case 'S': case 'w': case 'W':
                atom.value = kNone;
                return true;
            case 'p': case 'P':
                if (!unicode_) return true;
                atom.value = kNone;
                return parseProperty(c == 'P', atom.strings);
            case 'f': atom.value = '\f'; return true;
            case 'n': atom.value = '\n'; return true;
            case 'r': atom.value = '\r'; return true;
            case 't': atom.value = '\t'; return true;
            case 'v': atom.value = '\v'; return true;
            case 'c': {
                const int letter = peek();
                if (isLetter(letter) ||
                    (inClass && !unicode_ && (isDigit(letter) || letter == '_'))) {
                    ++at_;
                    atom.value = static_cast<uint32_t>(letter) % 32;
                    return true;
                }
                if (unicode_) return fail("Invalid unicode escape");
                // Annex B: the backslash is literal and the `c` comes next
                --at_;
                atom.value = '\\';
                return true;
            }
            case 'x': {
                uint32_t value;
                if (eatHex(2, value)) atom.value = value;
                else if (unicode_) return fail("Invalid escape");
                return true;
            }
            case 'u': {
                uint32_t value;
                if (eatUnicodeEscape(unicode_, value)) atom.value = value;
                else if (unicode_) return fail("Invalid Unicode escape");
                return true;
            }
            case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7':
                if (unicode_) {
                    if (c != '0' || isDigit(peek())) return fail("Invalid decimal escape");
                    atom.value = 0;
                    return true;
                }
                // LegacyOctalEscapeSequence: up to \377
                atom.value = static_cast<uint32_t>(c - '0');
                for (int digits = 1; digits < 3 && peek() >= '0' && peek() <= '7' && atom.value < 32; ++digits) {
                    atom.value = atom.value * 8 + static_cast<uint32_t>(peek() - '0');
                    ++at_;
                }
                return true;
            case 'k':
                incompleteReference_ = true;
                return true;
            default:
                break;
        }
        if (unicode_ && !isSyntaxCharacter(c) && c != '/') return fail("Invalid escape");
        return true;
    }

    // `{Name}` or `{Name=Value}` after \p or \P
    bool parseProperty(bool negated, bool& strings) {
        const auto word = [this] {
            const size_t start = at_;
            while (isLetter(peek()) || isDigit(peek()) || peek() == '_') ++at_;
            return text_.substr(start, at_ - start);
        };
        if (!eat('{')) return fail("Invalid property name");
        const std::string_view name = word();
        bool known;
        if (eat('=')) {
            const std::string_view value = word();
            if (name == "General_Category" || name == "gc") {
                known = contains(kGeneralCategories, value);
            } else {
                known = (name == "Script" || name == "sc" || name == "Script_Extensions" || name == "scx") &&
                        contains(kScripts, value);
            }
        } else {
            known = contains(kGeneralCategories, name) || contains(kBinaryProperties, name);
            if (!known && sets_ && !negated) known = strings = contains(kStringProperties, name);
        }
        if (!known || !eat('}')) return fail("Invalid property name");
        return true;
    }

    // ---- classes ----

    // After the `[` of a class without the v flag
    bool parseClass() {
        eat('^');
        while (!eat(']')) {
            Atom low;
            if (!parseClassAtom(low)) return false;
            if (peek() != '-' || peek(1) == ']') continue;
            ++at_;
            Atom high;
            if (!parseClassAtom(high)) return false;
            if (low.value == kNone || high.value == kNone) {
                // Annex B: the `-` is literal next to a set
                if (unicode_) return fail("Invalid character class");
            } else if (low.value > high.value) {
                return fail("Range out of order in character class");
            }
        }
        return true;
    }

    bool parseClassAtom(Atom& atom) {
        if (at_ >= text_.size()) return fail("Unterminated character class");
        if (peek() != '\\') {
            atom.value = nextCharacter();
            return true;
        }
        ++at_;
        return parseClassEscape(atom);
    }

    bool parseClassEscape(Atom& atom) {
        if (eat('b')) {
            atom.value = '\b';
            return true;
        }
        if (unicode_ && eat('-')) {
            atom.value = '-';
            return true;
        }
        return parseCharacterEscape(atom, true);
    }

    // After the `[` of a class with the v flag. `strings` becomes true when it
    // may match a string of other than one character.
    bool parseSetClass(bool& strings) {
        if (Utils::nativeStackLow()) {
            // Too deep to check: left to the regex engine
            at_ = text_.size();
            groups_.clear();
            tooDeep_ = true;
            return true;
        }
        const bool negated = eat('^');
        if (eat(']')) return true;
        Atom first;
        if (!parseSetOperand(first)) return false;
        if (tooDeep_) return true;
        strings = first.strings;
        const bool intersection = text_.substr(at_, 2) == "&&";
        if (intersection || text_.substr(at_, 2) == "--") {
            const std::string_view op = intersection ? "&&" : "--";
            while (!eat(']')) {
                if (at_ >= text_.size()) return fail("Unterminated character class");
                if (!eat(op) || (intersection && peek() == '&')) {
                    return fail("Invalid set operation in character class");
                }
                Atom operand;
                if (!parseSetOperand(operand)) return false;
                if (tooDeep_) return true;
                if (intersection) strings = strings && operand.strings;
            }
        } else {
            if (!finishSetRange(first)) return false;
            while (!eat(']')) {
                Atom operand;
                if (!parseSetOperand(operand)) return false;
                if (tooDeep_) return true;
                strings = strings || operand.strings;
                if (!finishSetRange(operand)) return false;
            }
        }
        if (negated && strings) return fail("Negated character class may contain strings");
        return true;
    }

    // The `-high` of a range whose low end is `low`
    bool finishSetRange(const Atom& low) {
        if (peek() != '-') return true;
        if (peek(1) == '-') return fail("Invalid set operation in character class");
        ++at_;
        Atom high;
        if (low.value == kNone) return fail("Invalid character class");
        if (!parseSetOperand(high)) return false;
        if (high.value == kNone) return tooDeep_ || fail("Invalid character class");
        if (low.value > high.value) return fail("Range out of order in character class");
        return true;
    }

    // ClassSetOperand: a nested class, \q{...}, or one character
    bool parseSetOperand(Atom& atom) {
        if (eat('[')) return parseSetClass(atom.strings);
        if (eat("\\q{")) return parseClassStrings(atom.strings);
        return parseSetCharacter(atom);
    }

    // ClassSetCharacter, or a set's escape
    bool parseSetCharacter(Atom& atom) {
        const int c = peek();
        if (c < 0) return fail("Unterminated character class");
        if (c == '\\') {
            ++at_;
            if (isOneOf(peek(), "&-!#%,:;<=>@`~")) {
                atom.value = static_cast<uint32_t>(peek());
                ++at_;
                return true;
            }
            return parseClassEscape(atom);
        }
        if (isOneOf(c, "()[]{}/-|")) return fail("Invalid character in character class");
        if (c == peek(1) && isOneOf(c, "&!#$%*+,.:;<=>?@^`~")) {
            return fail("Invalid set operation in character class");
        }
        atom.value = nextCharacter();
        return true;
    }

    // After `\q{`: strings separated by `|`
    bool parseClassStrings(bool& strings) {
        for (size_t length = 0;;) {
            const bool end = peek() == '}';
            if (end || peek() == '|') {
                if (length != 1) strings = true;
                length = 0;
                ++at_;
                if (end) return true;
                continue;
            }
            Atom atom;
            if (!parseSetCharacter(atom)) return false;
            if (atom.value == kNone) return fail("Invalid escape");
            ++length;
        }
    }

    std::string_view text_;
    size_t at_ = 0;
    const bool unicode_;   // u or v
    const bool sets_;      // v
    bool secondHalf_ = false;
    bool hasNamedGroup_ = false;
    bool incompleteReference_ = false;
    bool tooDeep_ = false;
    uint32_t groupCount_ = 0;
    uint32_t maxBackreference_ = 0;
    std::vector<Group> groups_;
    size_t alternative_ = 0;               // where the current one outside all groups began
    std::map<std::string, size_t> named_;  // where the last group of each name began
    std::vector<std::string> references_;
    const char* error_ = nullptr;
};

bool flagsAreValid(std::string_view flags) {
    for (size_t i = 0; i < flags.size(); ++i) {
        if (!isOneOf(flags[i], "dgimsuvy") || flags.find(flags[i]) != i) return false;
    }
    return flags.find('u') == std::string_view::npos || flags.find('v') == std::string_view::npos;
}

} // namespace

std::string regExpSyntaxError(std::string_view pattern, std::string_view flags) {
    if (!flagsAreValid(flags)) {
        return "Invalid regular expression flags '" + std::string(flags) + "'";
    }
    PatternValidator validator(pattern, flags.find('u') != std::string_view::npos,
                               flags.find('v') != std::string_view::npos);
    const char* error = validator.run();
    if (!error) return {};
    return "Invalid regular expression: /" + std::string(pattern) + "/" + std::string(flags) + ": " + error;
}

} // namespace Zepra::Frontend
