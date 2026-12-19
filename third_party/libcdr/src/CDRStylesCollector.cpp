/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 * This file is part of the libcdr project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "CDRStylesCollector.h"

#include "CDRInternalStream.h"
#include "libcdr_utils.h"

#ifndef DUMP_IMAGE
#define DUMP_IMAGE 0
#endif


libcdr::CDRStylesCollector::CDRStylesCollector(libcdr::CDRParserState &ps) :
  m_ps(ps), m_page(8.5, 11.0, -4.25, -5.5)
{
}

// CDR_DEBUG_BMP=1 时打印位图资源的收集情况，便于排查「图片没出来」
static bool dbgBmp()
{
  static int v = -1;
  if (v < 0) v = getenv("CDR_DEBUG_BMP") ? 1 : 0;
  return v != 0;
}

libcdr::CDRStylesCollector::~CDRStylesCollector()
{
}

void libcdr::CDRStylesCollector::collectBmp(unsigned imageId, unsigned colorModel, unsigned width, unsigned height, unsigned bpp, const std::vector<unsigned> &palette, const std::vector<unsigned char> &bitmap)
{
  if (dbgBmp())
    fprintf(stderr, "[bmp] collectBmp id=%u model=%u %ux%u bpp=%u bytes=%lu\n", imageId, colorModel,
            width, height, bpp, (unsigned long)bitmap.size());

  if (const char* bd = getenv("CDR_BMP_DUMP"))
  {
    char fn[512];
    snprintf(fn, sizeof(fn), "%s\\src_%u_%ux%u_bpp%u_model%u.bin", bd, imageId, width, height, bpp,
             colorModel);
    if (FILE* f = fopen(fn, "wb"))
    {
      fwrite(bitmap.empty() ? "" : (const char*)&bitmap[0], 1, bitmap.size(), f);
      fclose(f);
    }
  }

  if (height == 0)
    height = 1;

  auto tmpPixelSize = (unsigned)(height * width);
  if (tmpPixelSize < (unsigned)height) // overflow
    return;

  unsigned tmpDIBImageSize = tmpPixelSize * 4;
  if (tmpPixelSize > tmpDIBImageSize) // overflow !!!
    return;

  unsigned tmpDIBOffsetBits = 14 + 40;
  unsigned tmpDIBFileSize = tmpDIBOffsetBits + tmpDIBImageSize;
  if (tmpDIBImageSize > tmpDIBFileSize) // overflow !!!
    return;

  // Pixel conversion writes directly into a preallocated 32bpp DIB buffer
  // (the old code appended 4 bytes per pixel one by one, millions of calls).
  std::vector<unsigned char> out((size_t)tmpDIBFileSize, 0);
  auto put16 = [](unsigned char* p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)((v >> 8) & 0xFF); };
  auto put32 = [](unsigned char* p, unsigned v) { p[0] = (unsigned char)(v & 0xFF); p[1] = (unsigned char)((v >> 8) & 0xFF); p[2] = (unsigned char)((v >> 16) & 0xFF); p[3] = (unsigned char)((v >> 24) & 0xFF); };
  unsigned char* h = out.data();
  h[0] = 0x42; h[1] = 0x4D;                 // "BM"
  put32(h + 2, tmpDIBFileSize);             // Size
  put16(h + 6, 0); put16(h + 8, 0);         // Reserved
  put32(h + 10, tmpDIBOffsetBits);          // OffsetBits
  put32(h + 14, 40);                        // Info header size
  put32(h + 18, width);
  put32(h + 22, height);
  put16(h + 26, 1);                         // Planes
  put16(h + 28, 32);                        // BitCount
  put32(h + 30, 0);                         // Compression
  put32(h + 34, tmpDIBImageSize);           // SizeImage
  // remaining header fields stay zero

  unsigned long lineWidth = height ? (unsigned long)(bitmap.size() / height) : 0;
  const unsigned char* bp = bitmap.empty() ? nullptr : bitmap.data();
  unsigned char* dp = out.data() + 54;
  auto putPix = [](unsigned char*& d, unsigned rgb) {
    d[0] = (unsigned char)(rgb & 0xFF);
    d[1] = (unsigned char)((rgb >> 8) & 0xFF);
    d[2] = (unsigned char)((rgb >> 16) & 0xFF);
    d[3] = 0;
    d += 4;
  };
  size_t writtenPixels = 0;
  bool storeBMP = true;

  if (colorModel == 6)
  {
    for (unsigned j = 0; j < height; ++j)
    {
      unsigned i = 0, k = 0;
      const unsigned char* row = bp + (size_t)j * lineWidth;
      while (i < lineWidth && k < width)
      {
        unsigned l = 0;
        unsigned char c = row[i];
        i++;
        while (k < width && l < 8)
        {
          putPix(dp, (c & 0x80) ? 0xffffff : 0);
          ++writtenPixels;
          c <<= 1;
          ++l; ++k;
        }
      }
    }
  }
  else if (colorModel == 5)
  {
    unsigned lut[256];
    for (unsigned c = 0; c < 256; ++c)
      lut[c] = m_ps.getBMPColor(libcdr::CDRColor((unsigned short)colorModel, c));
    for (unsigned j = 0; j < height; ++j)
    {
      unsigned i = 0;
      const unsigned char* row = bp + (size_t)j * lineWidth;
      while (i < lineWidth && i < width)
      {
        putPix(dp, lut[row[i]]);
        ++writtenPixels;
        ++i;
      }
    }
  }
  else if (!palette.empty())
  {
    std::vector<unsigned> lut(palette.size());
    for (size_t p = 0; p < palette.size(); ++p)
      lut[p] = m_ps.getBMPColor(libcdr::CDRColor((unsigned short)colorModel, palette[p]));
    for (unsigned j = 0; j < height; ++j)
    {
      unsigned i = 0;
      const unsigned char* row = bp + (size_t)j * lineWidth;
      while (i < lineWidth && i < width)
      {
        unsigned long c = row[i];
        if (c >= palette.size())
          c = palette.size() - 1;
        putPix(dp, lut[c]);
        ++writtenPixels;
        ++i;
      }
    }
  }
  else if (bpp == 24 && lineWidth >= 3)
  {
    if (colorModel == 1 && width > 0)
    {
      // RGB color model: the old path called lcms once PER PIXEL. Convert one
      // row at a time through the same transform instead.
      std::vector<unsigned char> inRow((size_t)width * 3), outRow((size_t)width * 3);
      for (unsigned j = 0; j < height; ++j)
      {
        unsigned i = 0, k = 0;
        const unsigned char* row = bp + (size_t)j * lineWidth;
        while (i < lineWidth - 2 && k < width)
        {
          inRow[(size_t)k * 3 + 0] = row[i + 2];
          inRow[(size_t)k * 3 + 1] = row[i + 1];
          inRow[(size_t)k * 3 + 2] = row[i + 0];
          i += 3; ++k;
        }
        if (k)
        {
          m_ps.convertRGB8ToRGB8(inRow.data(), outRow.data(), k);
          for (unsigned t = 0; t < k; ++t)
          {
            dp[0] = outRow[(size_t)t * 3 + 2];
            dp[1] = outRow[(size_t)t * 3 + 1];
            dp[2] = outRow[(size_t)t * 3 + 0];
            dp[3] = 0;
            dp += 4;
          }
          writtenPixels += k;
        }
      }
    }
    else
    {
      for (unsigned j = 0; j < height; ++j)
      {
        unsigned i = 0, k = 0;
        const unsigned char* row = bp + (size_t)j * lineWidth;
        while (i < lineWidth - 2 && k < width)
        {
          unsigned c = ((unsigned)row[i + 2] << 16) | ((unsigned)row[i + 1] << 8) | ((unsigned)row[i]);
          i += 3;
          putPix(dp, m_ps.getBMPColor(libcdr::CDRColor((unsigned short)colorModel, c)));
          ++writtenPixels;
          ++k;
        }
      }
    }
  }
  else if (bpp == 32 && lineWidth >= 4)
  {
    if (colorModel == 3 && width > 0)
    {
      // CMYK 255: lcms per pixel took ~4.5s for a 3816x3816 photo; batch it.
      std::vector<unsigned char> inRow((size_t)width * 4), outRow((size_t)width * 3);
      for (unsigned j = 0; j < height; ++j)
      {
        unsigned i = 0, k = 0;
        const unsigned char* row = bp + (size_t)j * lineWidth;
        while (i < lineWidth - 3 && k < width)
        {
          memcpy(&inRow[(size_t)k * 4], row + i, 4);
          i += 4; ++k;
        }
        if (k)
        {
          m_ps.convertCMYK255ToRGB8(inRow.data(), outRow.data(), k);
          for (unsigned t = 0; t < k; ++t)
          {
            dp[0] = outRow[(size_t)t * 3 + 2];
            dp[1] = outRow[(size_t)t * 3 + 1];
            dp[2] = outRow[(size_t)t * 3 + 0];
            dp[3] = 0;
            dp += 4;
          }
          writtenPixels += k;
        }
      }
    }
    else
    {
      for (unsigned j = 0; j < height; ++j)
      {
        unsigned i = 0, k = 0;
        const unsigned char* row = bp + (size_t)j * lineWidth;
        while (i < lineWidth - 3 && k < width)
        {
          unsigned c = ((unsigned)row[i + 3] << 24) | ((unsigned)row[i + 2] << 16) |
                       ((unsigned)row[i + 1] << 8) | ((unsigned)row[i]);
          i += 4;
          putPix(dp, m_ps.getBMPColor(libcdr::CDRColor((unsigned short)colorModel, c)));
          ++writtenPixels;
          ++k;
        }
      }
    }
  }
  else
    storeBMP = false;

  if (storeBMP)
  {
    const size_t used = 54 + writtenPixels * 4;
    if (used != out.size())
      out.resize(used);
    if (dbgBmp()) fprintf(stderr, "[bmp]   stored id=%u dib=%lu\n", imageId, (unsigned long)out.size());
    m_ps.m_bmps[imageId] = librevenge::RVNGBinaryData(out.data(), (unsigned long)out.size());
  }
}

void libcdr::CDRStylesCollector::collectBmp(unsigned imageId, const std::vector<unsigned char> &bitmap)
{
  if (dbgBmp()) fprintf(stderr, "[bmp] collectBmpRaw id=%u bytes=%lu\n", imageId, (unsigned long)bitmap.size());
  librevenge::RVNGBinaryData image(&bitmap[0], bitmap.size());
#if DUMP_IMAGE
  librevenge::RVNGString filename;
  filename.sprintf("bitmap%.8x.bmp", imageId);
  FILE *f = fopen(filename.cstr(), "wb");
  if (f)
  {
    const unsigned char *tmpBuffer = image.getDataBuffer();
    for (unsigned long k = 0; k < image.size(); k++)
      fprintf(f, "%c",tmpBuffer[k]);
    fclose(f);
  }
#endif

  m_ps.m_bmps[imageId] = image;
}

void libcdr::CDRStylesCollector::collectPageSize(double width, double height, double offsetX, double offsetY)
{
  if (m_ps.m_pages.empty())
    m_page = CDRPage(width, height, offsetX, offsetY);
  else
    m_ps.m_pages.back() = CDRPage(width, height, offsetX, offsetY);
}

void libcdr::CDRStylesCollector::collectPage(unsigned /* level */)
{
  m_ps.m_pages.push_back(m_page);
}

void libcdr::CDRStylesCollector::collectBmpf(unsigned patternId, unsigned width, unsigned height, const std::vector<unsigned char> &pattern)
{
  m_ps.m_patterns[patternId] = CDRPattern(width, height, pattern);
}

void libcdr::CDRStylesCollector::collectColorProfile(const std::vector<unsigned char> &profile)
{
  if (!profile.empty())
    m_ps.setColorTransform(profile);
}

void libcdr::CDRStylesCollector::collectPaletteEntry(unsigned colorId, unsigned /* userId */, const libcdr::CDRColor &color)
{
  m_ps.m_documentPalette[colorId] = color;
}

void libcdr::CDRStylesCollector::collectText(unsigned textId, unsigned styleId, const std::vector<unsigned char> &data,
                                             const std::vector<unsigned char> &charDescriptions, const std::map<unsigned, CDRStyle> &styleOverrides)
{
  if (data.empty() && styleOverrides.empty())
    return;

  unsigned char tmpCharDescription = 0;
  unsigned i = 0;
  unsigned j = 0;
  std::vector<unsigned char> tmpTextData;
  CDRStyle defaultCharStyle, tmpCharStyle;
  m_ps.getRecursedStyle(defaultCharStyle, styleId);

  CDRTextLine line;
  for (i=0, j=0; i<charDescriptions.size() && j<data.size(); ++i)
  {
    tmpCharStyle = defaultCharStyle;
    auto iter = styleOverrides.find(tmpCharDescription & 0xfe);
    if (iter != styleOverrides.end())
      tmpCharStyle.overrideStyle(iter->second);
    if (charDescriptions[i] != tmpCharDescription)
    {
      librevenge::RVNGString text;
      if (!tmpTextData.empty())
      {
        if (tmpCharDescription & 0x01)
        {
          if (m_fileVersion >= 700)
            appendCharactersUTF16(text, tmpTextData);
          else
            appendCharacters(text, tmpTextData);
        }
        else
          appendCharacters(text, tmpTextData, tmpCharStyle.m_charSet);
      }
      line.append(CDRText(text, tmpCharStyle));
      tmpTextData.clear();
      tmpCharDescription = charDescriptions[i];

    }
    tmpTextData.push_back(data[j++]);
    if ((tmpCharDescription & 0x01) && (j < data.size()))
      tmpTextData.push_back(data[j++]);
  }
  librevenge::RVNGString text;
  if (!tmpTextData.empty())
  {
    if (tmpCharDescription & 0x01)
    {
      if (m_fileVersion >= 700)
        appendCharactersUTF16(text, tmpTextData);
      else
        appendCharacters(text, tmpTextData);
    }
    else
      appendCharacters(text, tmpTextData, tmpCharStyle.m_charSet);
  }
  line.append(CDRText(text, tmpCharStyle));
  CDR_DEBUG_MSG(("CDRStylesCollector::collectText - Text: %s\n", text.cstr()));

  std::vector<CDRTextLine> &paragraphVector = m_ps.m_texts[textId];
  paragraphVector.push_back(line);
}

void libcdr::CDRStylesCollector::collectStld(unsigned id, const CDRStyle &style)
{
  m_ps.m_styles[id] = style;
}

void libcdr::CDRStylesCollector::collectFillStyle(unsigned id, const CDRFillStyle &fillStyle)
{
  if (getenv("CDR_DEBUG_VECT"))
    fprintf(stderr, "[fill] id=%u type=%u imageId=%u\n", id, fillStyle.fillType,
            fillStyle.imageFill.id);
  m_ps.m_fillStyles[id] = fillStyle;
}

void libcdr::CDRStylesCollector::collectLineStyle(unsigned id, const CDRLineStyle &lineStyle)
{
  m_ps.m_lineStyles[id] = lineStyle;
}

/* vim:set shiftwidth=2 softtabstop=2 expandtab: */
