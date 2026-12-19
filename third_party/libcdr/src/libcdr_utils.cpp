/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 * This file is part of the libcdr project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "libcdr_utils.h"

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <cstdint>
#include <vector>

#define CDR_NUM_ELEMENTS(array) sizeof(array)/sizeof(array[0])

#define SURROGATE_VALUE(h,l) (((h) - 0xd800) * 0x400 + (l) - 0xdc00 + 0x10000)

namespace
{

// ---------------------------------------------------------------------------
// Encoding conversion without ICU.
//
// Upstream used ICU's charset detector and its converters.  PhotoX does not
// want a 30 MB ICU dependency for the two things libcdr actually needs, so the
// detection is a small heuristic and the conversion goes through
// MultiByteToWideChar on Windows (which knows every code page CorelDRAW ever
// wrote) with a CP1252 fallback elsewhere.  Everything below returns the same
// CDR charset ids the ICU based code returned.
// ---------------------------------------------------------------------------

static unsigned cdrCharsetToCodePage(unsigned short charset)
{
  switch (charset)
  {
  case 0x80: // SHIFTJIS
    return 932;
  case 0x81: // HANGUL
    return 949;
  case 0x86: // GB2312
    return 936;
  case 0x88: // CHINESEBIG5
    return 950;
  case 0xa1: // GREEK
    return 1253;
  case 0xa2: // TURKISH
    return 1254;
  case 0xa3: // VIETNAMESE
    return 1258;
  case 0xb1: // HEBREW
    return 1255;
  case 0xb2: // ARABIC
    return 1256;
  case 0xba: // BALTIC
    return 1257;
  case 0xcc: // RUSSIAN
    return 1251;
  case 0xde: // THAI
    return 874;
  case 0xee: // CENTRAL EUROPE
    return 1250;
  default:
    return 1252;
  }
}

static void decodeUtf16Le(std::vector<uint32_t> &out, const unsigned char *bytes, size_t length)
{
  size_t i = 0;
  while (i + 1 < length)
  {
    uint32_t unit = (uint32_t)bytes[i] | ((uint32_t)bytes[i + 1] << 8);
    i += 2;
    if (unit >= 0xd800 && unit <= 0xdbff && i + 1 < length)
    {
      const uint32_t low = (uint32_t)bytes[i] | ((uint32_t)bytes[i + 1] << 8);
      if (low >= 0xdc00 && low <= 0xdfff)
      {
        i += 2;
        unit = 0x10000 + ((unit - 0xd800) << 10) + (low - 0xdc00);
      }
    }
    out.push_back(unit);
  }
}

static void decodeCodePage(std::vector<uint32_t> &out, const unsigned char *bytes,
                           size_t length, unsigned codePage)
{
#if defined(_WIN32)
  // Corel stores a text block in the object's DBCS code page, but Latin symbols
  // inside it (e.g. the degree sign 0xB0 right before a 0x0D line break) stay
  // single-byte CP1252.  Feeding "B0 0D" to CP936 makes Windows consume the
  // line break as a bogus trail byte and emit '?'.  Walk DBCS blocks pair by
  // pair, falling back to CP1252 for isolated high bytes.
  if (length && (codePage == 932 || codePage == 936 || codePage == 949 || codePage == 950))
  {
    size_t i = 0;
    while (i < length)
    {
      const unsigned char b = bytes[i];
      if (b < 0x80)
      {
        out.push_back((uint32_t)b);
        ++i;
        continue;
      }
      if (i + 1 < length)
      {
        const unsigned char t = bytes[i + 1];
        const bool trailOk = t >= 0x40 && t <= 0xFE && t != 0x7F;
        if (trailOk)
        {
          const int n2 = ::MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS,
                                               (const char *)(bytes + i), 2, nullptr, 0);
          if (n2 > 0)
          {
            wchar_t w2[4] = {0};
            const int wr2 = ::MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS,
                                                 (const char *)(bytes + i), 2, w2, n2);
            if (wr2 > 0)
            {
              for (int k = 0; k < wr2; ++k) out.push_back((uint32_t)w2[k]);
              i += 2;
              continue;
            }
          }
        }
      }
      const int n1 = ::MultiByteToWideChar(1252, 0, (const char *)(bytes + i), 1, nullptr, 0);
      if (n1 > 0)
      {
        wchar_t w1[4] = {0};
        const int wr1 = ::MultiByteToWideChar(1252, 0, (const char *)(bytes + i), 1, w1, n1);
        if (wr1 > 0)
          for (int k = 0; k < wr1; ++k) out.push_back((uint32_t)w1[k]);
        else
          out.push_back((uint32_t)b);
      }
      else
        out.push_back((uint32_t)b);
      ++i;
    }
    return;
  }
  if (length)
  {
    const int needed = ::MultiByteToWideChar(codePage, 0, (const char *)bytes,
                                             (int)length, nullptr, 0);
    if (needed > 0)
    {
      std::vector<wchar_t> wide((size_t)needed + 1, 0);
      const int written = ::MultiByteToWideChar(codePage, 0, (const char *)bytes,
                                                (int)length, &wide[0], needed);
      if (written > 0)
      {
        decodeUtf16Le(out, (const unsigned char *)&wide[0],
                      (size_t)written * sizeof(wchar_t));
        return;
      }
    }
  }
#else
  (void)codePage;
#endif

  // Portable fallback: CP1252, a superset of ISO-8859-1 with the usual
  // 0x80..0x9f punctuation.  Double byte pages (932/936/949/950) cannot be
  // decoded without tables and degrade to this one outside Windows.
  static const uint32_t cp1252High[32] =
  {
    0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
    0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008d, 0x017d, 0x008f,
    0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178
  };
  for (size_t i = 0; i < length; ++i)
  {
    const unsigned char c = bytes[i];
    if (c < 0x80)
      out.push_back(c);
    else if (c < 0xa0)
      out.push_back(cp1252High[c - 0x80]);
    else
      out.push_back(c);
  }
}

// A charset guess, mirroring what the ICU detector was used for: the caller
// only asks when the file did not say which encoding it used.  ASCII is
// reported as "unknown" (charset 0), the double byte pages are told apart by
// counting how many pairs each of them accepts.
static unsigned short getEncoding(const unsigned char *buffer, unsigned long bufferLength)
{
  if (!buffer || bufferLength == 0)
    return 0;

  if (bufferLength >= 3 && buffer[0] == 0xef && buffer[1] == 0xbb && buffer[2] == 0xbf)
    return 0;

  bool hasHighByte = false;
  for (unsigned long i = 0; i < bufferLength; ++i)
  {
    if (buffer[i] >= 0x80)
    {
      hasHighByte = true;
      break;
    }
  }
  if (!hasHighByte)
    return 0;

  unsigned long pairs = 0, gb = 0, big5 = 0, sjis = 0, hangul = 0;
  for (unsigned long i = 0; i + 1 < bufferLength; ++i)
  {
    const unsigned char lead = buffer[i];
    const unsigned char trail = buffer[i + 1];
    if (lead < 0x80)
      continue;
    ++pairs;
    ++i;                       // the pair is consumed
    if (lead >= 0xa1 && lead <= 0xf7 && trail >= 0xa1 && trail <= 0xfe)
      ++gb;                    // GB2312 is checked first: its range is the
    if (lead >= 0xa1 && lead <= 0xf9 && trail >= 0x40 && trail <= 0x7e)
      ++big5;                  // narrowest, so a match is the strongest hint
    if (lead >= 0x81 && lead <= 0x9f && trail >= 0x40 && trail <= 0xfc)
      ++sjis;
    if (lead >= 0x81 && lead <= 0xfe && trail >= 0x41 && trail <= 0xfe)
      ++hangul;
  }

  if (!pairs)
    return 0;
  if (gb * 10 >= pairs * 8)
    return 0x86;
  if (big5 * 10 >= pairs * 8)
    return 0x88;
  if (sjis * 10 >= pairs * 8)
    return 0x80;
  if (hangul * 10 >= pairs * 8)
    return 0x81;
  return 0;
}

static void _appendUCS4(librevenge::RVNGString &text, uint32_t ucs4Character)
{
  // Convert carriage returns to new line characters
  // Writerperfect/LibreOffice will replace them by <text:line-break>
  if (ucs4Character == (uint32_t) 0x0d)
    ucs4Character = (uint32_t) '\n';

  unsigned char outbuf[5];
  int length = 0;
  if (ucs4Character < 0x80)
    outbuf[length++] = (unsigned char)ucs4Character;
  else if (ucs4Character < 0x800)
  {
    outbuf[length++] = (unsigned char)(0xc0 | (ucs4Character >> 6));
    outbuf[length++] = (unsigned char)(0x80 | (ucs4Character & 0x3f));
  }
  else if (ucs4Character < 0x10000)
  {
    outbuf[length++] = (unsigned char)(0xe0 | (ucs4Character >> 12));
    outbuf[length++] = (unsigned char)(0x80 | ((ucs4Character >> 6) & 0x3f));
    outbuf[length++] = (unsigned char)(0x80 | (ucs4Character & 0x3f));
  }
  else
  {
    outbuf[length++] = (unsigned char)(0xf0 | (ucs4Character >> 18));
    outbuf[length++] = (unsigned char)(0x80 | ((ucs4Character >> 12) & 0x3f));
    outbuf[length++] = (unsigned char)(0x80 | ((ucs4Character >> 6) & 0x3f));
    outbuf[length++] = (unsigned char)(0x80 | (ucs4Character & 0x3f));
  }
  outbuf[length] = 0;

  text.append((char *)outbuf);
}

} // anonymous namespace

uint8_t libcdr::readU8(librevenge::RVNGInputStream *input, bool /* bigEndian */)
{
  if (!input || input->isEnd())
  {
    CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
    throw EndOfStreamException();
  }
  unsigned long numBytesRead;
  uint8_t const *p = input->read(sizeof(uint8_t), numBytesRead);

  if (p && numBytesRead == sizeof(uint8_t))
    return *(uint8_t const *)(p);
  CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
  throw EndOfStreamException();
}

uint16_t libcdr::readU16(librevenge::RVNGInputStream *input, bool bigEndian)
{
  if (!input || input->isEnd())
  {
    CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
    throw EndOfStreamException();
  }
  unsigned long numBytesRead;
  uint8_t const *p = input->read(sizeof(uint16_t), numBytesRead);

  if (p && numBytesRead == sizeof(uint16_t))
  {
    if (bigEndian)
      return (uint16_t)(p[1]|((uint16_t)p[0]<<8));
    return (uint16_t)(p[0]|((uint16_t)p[1]<<8));
  }
  CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
  throw EndOfStreamException();
}

int16_t libcdr::readS16(librevenge::RVNGInputStream *input, bool bigEndian)
{
  return (int16_t)readU16(input, bigEndian);
}

uint32_t libcdr::readU32(librevenge::RVNGInputStream *input, bool bigEndian)
{
  if (!input || input->isEnd())
  {
    CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
    throw EndOfStreamException();
  }
  unsigned long numBytesRead;
  uint8_t const *p = input->read(sizeof(uint32_t), numBytesRead);

  if (p && numBytesRead == sizeof(uint32_t))
  {
    if (bigEndian)
      return (uint32_t)p[3]|((uint32_t)p[2]<<8)|((uint32_t)p[1]<<16)|((uint32_t)p[0]<<24);
    return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
  }
  CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
  throw EndOfStreamException();
}

int32_t libcdr::readS32(librevenge::RVNGInputStream *input, bool bigEndian)
{
  return (int32_t)readU32(input, bigEndian);
}

uint64_t libcdr::readU64(librevenge::RVNGInputStream *input, bool bigEndian)
{
  if (!input || input->isEnd())
  {
    CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
    throw EndOfStreamException();
  }
  unsigned long numBytesRead;
  uint8_t const *p = input->read(sizeof(uint64_t), numBytesRead);

  if (p && numBytesRead == sizeof(uint64_t))
  {
    if (bigEndian)
      return (uint64_t)p[7]|((uint64_t)p[6]<<8)|((uint64_t)p[5]<<16)|((uint64_t)p[4]<<24)|((uint64_t)p[3]<<32)|((uint64_t)p[2]<<40)|((uint64_t)p[1]<<48)|((uint64_t)p[0]<<56);
    return (uint64_t)p[0]|((uint64_t)p[1]<<8)|((uint64_t)p[2]<<16)|((uint64_t)p[3]<<24)|((uint64_t)p[4]<<32)|((uint64_t)p[5]<<40)|((uint64_t)p[6]<<48)|((uint64_t)p[7]<<56);
  }
  CDR_DEBUG_MSG(("Throwing EndOfStreamException\n"));
  throw EndOfStreamException();
}

double libcdr::readDouble(librevenge::RVNGInputStream *input, bool bigEndian)
{
  union
  {
    uint64_t u;
    double d;
  } tmpUnion;

  tmpUnion.u = readU64(input, bigEndian);

  return tmpUnion.d;
}

double libcdr::readFixedPoint(librevenge::RVNGInputStream *input, bool bigEndian)
{
  unsigned fixedPointNumber = readU32(input, bigEndian);
  auto fixedPointNumberIntegerPart = (short)((fixedPointNumber & 0xFFFF0000) >> 16);
  auto fixedPointNumberFractionalPart = (double)((double)(fixedPointNumber & 0x0000FFFF)/(double)0xFFFF);
  return ((double)fixedPointNumberIntegerPart + fixedPointNumberFractionalPart);
}

unsigned long libcdr::getLength(librevenge::RVNGInputStream *const input)
{
  if (!input)
    throw EndOfStreamException();

  const long orig = input->tell();
  long end = 0;

  if (input->seek(0, librevenge::RVNG_SEEK_END) == 0)
  {
    end = input->tell();
  }
  else
  {
    // RVNG_SEEK_END does not work. Use the harder way.
    if (input->seek(0, librevenge::RVNG_SEEK_SET) != 0)
      throw EndOfStreamException();
    while (!input->isEnd())
    {
      readU8(input);
      ++end;
    }
  }
  assert(end >= 0);

  if (input->seek(orig, librevenge::RVNG_SEEK_SET) != 0)
    throw EndOfStreamException();

  return static_cast<unsigned long>(end);
}

unsigned long libcdr::getRemainingLength(librevenge::RVNGInputStream *const input)
{
  return getLength(input) - static_cast<unsigned long>(input->tell());
}

int libcdr::cdr_round(double d)
{
  return (d>0) ? int(d+0.5) : int(d-0.5);
}

void libcdr::writeU16(librevenge::RVNGBinaryData &buffer, const int value)
{
  buffer.append((unsigned char)(value & 0xFF));
  buffer.append((unsigned char)((value >> 8) & 0xFF));
}

void libcdr::writeU32(librevenge::RVNGBinaryData &buffer, const int value)
{
  buffer.append((unsigned char)(value & 0xFF));
  buffer.append((unsigned char)((value >> 8) & 0xFF));
  buffer.append((unsigned char)((value >> 16) & 0xFF));
  buffer.append((unsigned char)((value >> 24) & 0xFF));
}

void libcdr::appendCharacters(librevenge::RVNGString &text, std::vector<unsigned char> characters, unsigned short charset)
{
  if (characters.empty())
    return;
  static const uint32_t symbolmap [] =
  {
    0x0020, 0x0021, 0x2200, 0x0023, 0x2203, 0x0025, 0x0026, 0x220D, // 0x20 ..
    0x0028, 0x0029, 0x2217, 0x002B, 0x002C, 0x2212, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x2245, 0x0391, 0x0392, 0x03A7, 0x0394, 0x0395, 0x03A6, 0x0393,
    0x0397, 0x0399, 0x03D1, 0x039A, 0x039B, 0x039C, 0x039D, 0x039F,
    0x03A0, 0x0398, 0x03A1, 0x03A3, 0x03A4, 0x03A5, 0x03C2, 0x03A9,
    0x039E, 0x03A8, 0x0396, 0x005B, 0x2234, 0x005D, 0x22A5, 0x005F,
    0xF8E5, 0x03B1, 0x03B2, 0x03C7, 0x03B4, 0x03B5, 0x03C6, 0x03B3,
    0x03B7, 0x03B9, 0x03D5, 0x03BA, 0x03BB, 0x03BC, 0x03BD, 0x03BF,
    0x03C0, 0x03B8, 0x03C1, 0x03C3, 0x03C4, 0x03C5, 0x03D6, 0x03C9,
    0x03BE, 0x03C8, 0x03B6, 0x007B, 0x007C, 0x007D, 0x223C, 0x0020, // .. 0x7F
    0x0080, 0x0081, 0x0082, 0x0083, 0x0084, 0x0085, 0x0086, 0x0087,
    0x0088, 0x0089, 0x008a, 0x008b, 0x008c, 0x008d, 0x008e, 0x008f,
    0x0090, 0x0091, 0x0092, 0x0093, 0x0094, 0x0095, 0x0096, 0x0097,
    0x0098, 0x0099, 0x009a, 0x009b, 0x009c, 0x009d, 0x009E, 0x009f,
    0x20AC, 0x03D2, 0x2032, 0x2264, 0x2044, 0x221E, 0x0192, 0x2663, // 0xA0 ..
    0x2666, 0x2665, 0x2660, 0x2194, 0x2190, 0x2191, 0x2192, 0x2193,
    0x00B0, 0x00B1, 0x2033, 0x2265, 0x00D7, 0x221D, 0x2202, 0x2022,
    0x00F7, 0x2260, 0x2261, 0x2248, 0x2026, 0x23D0, 0x23AF, 0x21B5,
    0x2135, 0x2111, 0x211C, 0x2118, 0x2297, 0x2295, 0x2205, 0x2229,
    0x222A, 0x2283, 0x2287, 0x2284, 0x2282, 0x2286, 0x2208, 0x2209,
    0x2220, 0x2207, 0x00AE, 0x00A9, 0x2122, 0x220F, 0x221A, 0x22C5,
    0x00AC, 0x2227, 0x2228, 0x21D4, 0x21D0, 0x21D1, 0x21D2, 0x21D3,
    0x25CA, 0x3008, 0x00AE, 0x00A9, 0x2122, 0x2211, 0x239B, 0x239C,
    0x239D, 0x23A1, 0x23A2, 0x23A3, 0x23A7, 0x23A8, 0x23A9, 0x23AA,
    0xF8FF, 0x3009, 0x222B, 0x2320, 0x23AE, 0x2321, 0x239E, 0x239F,
    0x23A0, 0x23A4, 0x23A5, 0x23A6, 0x23AB, 0x23AC, 0x23AD, 0x0020  // .. 0xFE
  };

  if (!charset && !characters.empty())
    charset = getEncoding(&characters[0], characters.size());

  if (getenv("CDR_DEBUG_TEXT"))
  {
    fprintf(stderr, "[text] charset=0x%02x len=%lu bytes=", charset, (unsigned long)characters.size());
    for (size_t i = 0; i < characters.size() && i < 12; ++i)
      fprintf(stderr, "%02x ", characters[i]);
    fprintf(stderr, "\n");
  }

  if (charset == 0x02) // SYMBOL
  {
    uint32_t ucs4Character = 0;
    for (std::vector<unsigned char>::const_iterator iter = characters.begin();
         iter != characters.end(); ++iter)
    {
      if (*iter < 0x20)
        ucs4Character = 0x20;
      else
        ucs4Character = symbolmap[*iter - 0x20];
      _appendUCS4(text, ucs4Character);
    }
  }
  else
  {
    std::vector<uint32_t> ucs4;
    decodeCodePage(ucs4, &characters[0], characters.size(), cdrCharsetToCodePage(charset));
    for (std::vector<uint32_t>::const_iterator iter = ucs4.begin(); iter != ucs4.end(); ++iter)
      _appendUCS4(text, *iter);
  }
}

void libcdr::appendCharacters(librevenge::RVNGString &text, std::vector<unsigned char> characters)
{
  if (characters.empty())
    return;

  // CDR 5/6 里部分远东文字是按双字节代码页（GBK/Big5）原样存的，若当 UTF-16
  // 解就会把「D6 D0」读成一个码点 U+D6D0，显示成韩文般的乱码（区徽.cdr 的
  // 「中华人民共和国」就是这样）。这里先按双字节特征判断：一对字节都落在
  // DBCS 的合法区间时才走代码页解码。
  {
    size_t pairs = 0;
    bool dbcs = true;
    for (size_t i = 0; i + 1 < characters.size(); i += 2)
    {
      const unsigned char b0 = characters[i];
      const unsigned char b1 = characters[i + 1];
      if (b0 < 0x81 || b0 > 0xFE || b1 < 0x40 || b1 > 0xFE)
      {
        dbcs = false;
        break;
      }
      ++pairs;
    }
    if (dbcs && pairs > 0)
    {
      // 字节顺序不固定：同一份文件里可能是 D6 D0（正序）也可能是 D0 D6（按 UTF-16
      // 小端写反的）。两种都解一次，挑「解出来的汉字更多」的那个。
      std::vector<unsigned char> swapped(characters);
      for (size_t i = 0; i + 1 < swapped.size(); i += 2)
        std::swap(swapped[i], swapped[i + 1]);
      unsigned bestScore = 0;
      std::vector<uint32_t> best;
      const unsigned char* probes[2] = {&characters[0], &swapped[0]};
      for (int k = 0; k < 2; ++k)
      {
        std::vector<uint32_t> ucs4;
        decodeCodePage(ucs4, probes[k], characters.size(), 936);
        unsigned cjk = 0;
        for (size_t i = 0; i < ucs4.size(); ++i)
          if (ucs4[i] >= 0x4E00 && ucs4[i] <= 0x9FFF) ++cjk;
        if (cjk > bestScore)
        {
          bestScore = cjk;
          best = ucs4;
        }
      }
      if (!best.empty() && bestScore > 0)
      {
        for (std::vector<uint32_t>::const_iterator iter = best.begin(); iter != best.end(); ++iter)
          _appendUCS4(text, *iter);
        return;
      }
    }
  }

  std::vector<uint32_t> ucs4;
  decodeUtf16Le(ucs4, &characters[0], characters.size());
  for (std::vector<uint32_t>::const_iterator iter = ucs4.begin(); iter != ucs4.end(); ++iter)
    _appendUCS4(text, *iter);
}

void libcdr::appendCharactersUTF16(librevenge::RVNGString &text, std::vector<unsigned char> characters)
{
  if (characters.empty())
    return;
  std::vector<uint32_t> ucs4;
  decodeUtf16Le(ucs4, &characters[0], characters.size());
  for (std::vector<uint32_t>::const_iterator iter = ucs4.begin(); iter != ucs4.end(); ++iter)
    _appendUCS4(text, *iter);
}

void libcdr::appendUTF8Characters(librevenge::RVNGString &text, std::vector<unsigned char> characters)
{
  if (characters.empty())
    return;

  for (std::vector<unsigned char>::const_iterator iter = characters.begin(); iter != characters.end(); ++iter)
    text.append((char)*iter);
}

#ifdef DEBUG

void libcdr::debugPrint(const char *const format, ...)
{
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
}

const char *libcdr::toFourCC(unsigned value, bool bigEndian)
{
  static char sValue[5] = { 0, 0, 0, 0, 0 };
  if (bigEndian)
  {
    sValue[3] = (char)(value & 0xff);
    sValue[2] = (char)((value & 0xff00) >> 8);
    sValue[1] = (char)((value & 0xff0000) >> 16);
    sValue[0] = (char)((value & 0xff000000) >> 24);
  }
  else
  {
    sValue[0] = (char)(value & 0xff);
    sValue[1] = (char)((value & 0xff00) >> 8);
    sValue[2] = (char)((value & 0xff0000) >> 16);
    sValue[3] = (char)((value & 0xff000000) >> 24);
  }
  return sValue;
}
#endif

/* vim:set shiftwidth=2 softtabstop=2 expandtab: */
