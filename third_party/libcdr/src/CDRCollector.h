/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 * This file is part of the libcdr project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef __CDRCOLLECTOR_H__
#define __CDRCOLLECTOR_H__

#include <map>
#include <set>
#include <utility>
#include <vector>

#include <librevenge/librevenge.h>
#include <librevenge-stream/librevenge-stream.h>

#include <lcms2.h>

#include "CDRTypes.h"

namespace libcdr
{

class CDRPath;
class CDRTransforms;

class CDRParserState
{
public:
  CDRParserState();
  ~CDRParserState();
  std::map<unsigned, librevenge::RVNGBinaryData> m_bmps;
  std::map<unsigned, CDRPattern> m_patterns;
  std::map<unsigned, librevenge::RVNGBinaryData> m_vects;
  // vect/clpt 内容的画布框（页面坐标），页面收尾时把没被 10 号填充引用的内容
  // 当图片贴回页面用
  std::map<unsigned, CDRBox> m_vectBoxes;
  // 每段 clpt 内容里所有图元包围盒的并集（内容自身的坐标空间）。
  // 老版文件里它就是这段内容的实际落位，和生成的 SVG viewBox 一致。
  std::map<unsigned, CDRBox> m_vectContent;
  std::vector<CDRPage> m_pages;
  std::map<unsigned, CDRColor> m_documentPalette;
  std::map<unsigned, std::vector<CDRTextLine> > m_texts;
  std::map<unsigned, CDRStyle> m_styles;
  std::map<unsigned, CDRFillStyle> m_fillStyles;
  std::map<unsigned, CDRLineStyle> m_lineStyles;

  // PowerClip recovery for CDR X6+ files whose PowerClip (clpt) content is
  // never referenced by a fill style of type 10. Without help libcdr would
  // silently drop that content. When m_clptDirect is set, CDRDocument::parse
  // runs a dry content pass (m_clptDryRun) to collect the clpt canvases and
  // the page object boxes, assigns each canvas to a page (m_clptPage maps
  // the clpt spnd to a page index) and in the real pass the content collector
  // draws the clpt content on top of its page.
  bool m_clptDirect;
  bool m_clptDryRun;
  std::map<unsigned, unsigned> m_clptPage;  // clpt spnd -> page index
  std::map<unsigned, CDRBox> m_clptFrame;   // clpt spnd -> bounding box of the
                                            // container object it was matched to
  std::map<unsigned, CDRBox> m_clptCanvasBox; // clpt spnd -> its content canvas
  std::set<unsigned> m_usedVectIds;           // clpt spnds really used by a
                                              // type-10 fill (don't draw twice)
  std::set<unsigned> m_clptGuessFrames;       // 框是“猜”出来的：只用来占位/统计，
                                              // 不能拿去裁剪或缩放内容
  // 页面对象框（来自 dry run），用于给没有 spnd 的孤立 vect 内容找落框/页面
  std::map<unsigned, std::vector<CDRBox> > m_pageObjectBoxes;

  unsigned _getRGBColor(const CDRColor &color);
  unsigned getBMPColor(const CDRColor &color);
  // Batch conversions used for bitmap decoding (same transforms as getBMPColor,
  // but one lcms call per row instead of one per pixel).
  void convertRGB8ToRGB8(const unsigned char *in, unsigned char *out, unsigned long n);
  void convertCMYK255ToRGB8(const unsigned char *in, unsigned char *out, unsigned long n);
  librevenge::RVNGString getRGBColorString(const CDRColor &color);
  cmsHTRANSFORM m_colorTransformCMYK2RGB;
  cmsHTRANSFORM m_colorTransformCMYK8;
  cmsHTRANSFORM m_colorTransformLab2RGB;
  cmsHTRANSFORM m_colorTransformRGB2RGB;

  void setColorTransform(const std::vector<unsigned char> &profile);
  void setColorTransform(librevenge::RVNGInputStream *input);
  void getRecursedStyle(CDRStyle &style, unsigned styleId);

private:
  CDRParserState(const CDRParserState &);
  CDRParserState &operator=(const CDRParserState &);
};

class CDRCollector
{
public:
  CDRCollector() {}
  virtual ~CDRCollector() {}

  // collector functions
  virtual void collectPage(unsigned level) = 0;
  virtual void collectObject(unsigned level) = 0;
  virtual void collectGroup(unsigned level) = 0;
  virtual void collectVect(unsigned level) = 0;
  // 解析器在进入 clpt 列表前置位，收集器据此知道这段内容属于 PowerClip
  bool m_pendingClpt = false;
  // 当前文件的 CDR 版本号（如 500/600/2300），由解析器读取文件头时写入；
  // 文本解码据此判断能否套用老版 CDR 5/6 的 GBK 双字节启发式
  unsigned m_fileVersion = 0;
  virtual void collectOtherList() = 0;
  virtual void collectPath(const CDRPath &path) = 0;
  virtual void collectLevel(unsigned level) = 0;
  virtual void collectTransform(const CDRTransforms &transforms, bool considerGroupTransform) = 0;
  virtual void collectFillStyle(unsigned id, const CDRFillStyle &fillStyle) = 0;
  virtual void collectFillStyleId(unsigned id) = 0;
  virtual void collectLineStyle(unsigned id, const CDRLineStyle &lineStyle) = 0;
  virtual void collectLineStyleId(unsigned id) = 0;
  virtual void collectRotate(double angle, double cx, double cy) = 0;
  virtual void collectFlags(unsigned flags, bool considerFlags) = 0;
  virtual void collectPageSize(double width, double height, double offsetX, double offsetY) = 0;
  virtual void collectPolygonTransform(unsigned numAngles, unsigned nextPoint, double rx, double ry, double cx, double cy) = 0;
  virtual void collectBitmap(unsigned imageId, double x1, double x2, double y1, double y2) = 0;
  virtual void collectBmp(unsigned imageId, unsigned colorModel, unsigned width, unsigned height, unsigned bpp, const std::vector<unsigned> &palette, const std::vector<unsigned char> &bitmap) = 0;
  virtual void collectBmp(unsigned imageId, const std::vector<unsigned char> &bitmap) = 0;
  virtual void collectBmpf(unsigned patternId, unsigned width, unsigned height, const std::vector<unsigned char> &pattern) = 0;
  virtual void collectPpdt(const std::vector<std::pair<double, double> > &points, const std::vector<unsigned> &knotVector) = 0;
  virtual void collectFillTransform(const CDRTransforms &fillTrafos) = 0;
  virtual void collectFillOpacity(double opacity) = 0;
  // 填充透明度的起止值（Corel 允许给填充挂一个“透明度渐变”，
  // 例如展厅施工的地面椭圆就是 0.83 → 1.0 由黄渐变到全透明）
  virtual void collectFillTransparencyRange(double start, double end) = 0;
  virtual void collectPolygon() = 0;
  virtual void collectSpline() = 0;
  virtual void collectColorProfile(const std::vector<unsigned char> &profile) = 0;
  virtual void collectBBox(double x0, double y0, double x1, double y1) = 0;
  virtual void collectSpnd(unsigned spnd) = 0;
  virtual void collectVectorPattern(unsigned id, const librevenge::RVNGBinaryData &data) = 0;
  virtual void collectPaletteEntry(unsigned colorId, unsigned userId, const CDRColor &color) = 0;
  virtual void collectText(unsigned textId, unsigned styleId, const std::vector<unsigned char> &data,
                           const std::vector<unsigned char> &charDescriptions, const std::map<unsigned, CDRStyle> &styleOverrides) = 0;
  virtual void collectArtisticText(double x, double y) = 0;
  virtual void collectParagraphText(double x, double y, double width, double height) = 0;
  virtual void collectStld(unsigned id, const CDRStyle &style) = 0;
  virtual void collectStyleId(unsigned id) = 0;
};

} // namespace libcdr

#endif /* __CDRCOLLECTOR_H__ */
/* vim:set shiftwidth=2 softtabstop=2 expandtab: */

