/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 * This file is part of the libcdr project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef __CDRCONTENTCOLLECTOR_H__
#define __CDRCONTENTCOLLECTOR_H__

#include <map>
#include <memory>
#include <utility>
#include <vector>
#include <stack>
#include <queue>

#include <librevenge/librevenge.h>

#include "CDROutputElementList.h"
#include "CDRTransforms.h"
#include "CDRTypes.h"
#include "CDRPath.h"
#include "CDRCollector.h"

namespace libcdr
{

/// One deferred PowerClip content unit: the flattened output elements of a
/// clpt plus (in direct mode) the bounding box of the container object the
/// content must be clipped to, in the output coordinates of its page.
struct ClptDeferredUnit
{
  std::vector<CDROutputElementList> lists;
  unsigned spnd = 0;
  bool hasClip = false;
  double clipX = 0.0, clipY = 0.0, clipW = 0.0, clipH = 0.0;
  // clpt 内容是自成一套坐标（小数值）时，用它把内容缩放/平移到容器框里
  bool hasXform = false;
  double scale = 1.0, dx = 0.0, dy = 0.0;
  // 容器框（页面坐标）。vect 列表紧跟在它的容器对象后面时，m_currentBBox 就是
  // 容器框；渲染侧据此把内容裁到容器形状里（内容本身已在页坐标里，不缩放）。
  bool hasFrame = false;
  double frameX = 0.0, frameY = 0.0, frameW = 0.0, frameH = 0.0;
};

class CDRContentCollector : public CDRCollector
{
public:
  CDRContentCollector(CDRParserState &ps, librevenge::RVNGDrawingInterface *painter, bool reverseOrder = true);
  ~CDRContentCollector() override;

  // Filled during a dry-run pass (CDRParserState::m_clptDryRun) and read by
  // CDRDocument::parse to compute the PowerClip page assignment:
  // - clpt spnd -> canvas bounding box (in object/page space)
  // - page index -> bounding boxes of the page objects
  std::map<unsigned, CDRBox> m_dryClptCanvases;
  // - clpt spnd -> bounding box of the object that owns the clpt（容器对象，
  //   页面坐标系）。有些文件的 clpt 内容是自成一套坐标（小数值），光靠
  //   canvas 和页面对象框对不上，得靠容器框来认领页面
  std::map<unsigned, CDRBox> m_dryClptFrames;
  std::map<unsigned, std::vector<CDRBox> > m_dryPageObjectBoxes;
  // - clpt spnd -> 容器对象的 spnd（页面对象），用于直接查它的框
  std::map<unsigned, unsigned> m_dryClptOwnerSpnd;
  // - page -> (对象 spnd -> 框)，页面对象的框按 spnd 索引
  std::map<unsigned, std::map<unsigned, CDRBox> > m_dryPageObjBySpnd;

  // collector functions
  void collectPage(unsigned level) override;
  void collectObject(unsigned level) override;
  void collectGroup(unsigned level) override;
  void collectVect(unsigned level) override;
  void collectOtherList() override;
  void collectPath(const CDRPath &path) override;
  void collectLevel(unsigned level) override;
  void collectTransform(const CDRTransforms &transforms, bool considerGroupTransform) override;
  void collectFillStyle(unsigned,const CDRFillStyle &) override {}
  void collectFillStyleId(unsigned id) override;
  void collectLineStyle(unsigned,const CDRLineStyle &) override {}
  void collectLineStyleId(unsigned id) override;
  void collectRotate(double angle, double cx, double cy) override;
  void collectFlags(unsigned flags, bool considerFlags) override;
  void collectPageSize(double, double, double, double) override {}
  void collectPolygonTransform(unsigned numAngles, unsigned nextPoint, double rx, double ry, double cx, double cy) override;
  void collectBitmap(unsigned imageId, double x1, double x2, double y1, double y2) override;
  void collectBmp(unsigned, unsigned, unsigned, unsigned, unsigned, const std::vector<unsigned> &, const std::vector<unsigned char> &) override {}
  void collectBmp(unsigned, const std::vector<unsigned char> &) override {}
  void collectBmpf(unsigned, unsigned, unsigned, const std::vector<unsigned char> &) override {}
  void collectPpdt(const std::vector<std::pair<double, double> > &points, const std::vector<unsigned> &knotVector) override;
  void collectFillTransform(const CDRTransforms &fillTrafo) override;
  void collectFillOpacity(double opacity) override;
  void collectFillTransparencyRange(double start, double end) override;
  void collectPolygon() override;
  void collectSpline() override;
  void collectColorProfile(const std::vector<unsigned char> &) override {}
  void collectBBox(double x0, double y0, double x1, double y1) override;
  void collectSpnd(unsigned spnd) override;
  void collectVectorPattern(unsigned id, const librevenge::RVNGBinaryData &data) override;
  void collectPaletteEntry(unsigned, unsigned, const CDRColor &) override {}
  void collectText(unsigned, unsigned, const std::vector<unsigned char> &,
                   const std::vector<unsigned char> &, const std::map<unsigned, CDRStyle> &) override {}
  void collectArtisticText(double x, double y) override;
  void collectParagraphText(double x, double y, double width, double height) override;
  void collectStld(unsigned, const CDRStyle &) override {}
  void collectStyleId(unsigned styleId) override;

private:
  CDRContentCollector(const CDRContentCollector &);
  CDRContentCollector &operator=(const CDRContentCollector &);

  // helper functions
  void _startDocument();
  void _endDocument();
  void _startPage(double width, double height);
  void _endPage();
  void _flushCurrentPath();

  void _fillProperties(librevenge::RVNGPropertyList &propList);
  void _lineProperties(librevenge::RVNGPropertyList &propList);
  void _generateBitmapFromPattern(librevenge::RVNGBinaryData &bitmap, const CDRPattern &pattern, const CDRColor &fgColor, const CDRColor &bgColor);

  librevenge::RVNGDrawingInterface *m_painter;

  bool m_isDocumentStarted;
  bool m_isPageProperties;
  bool m_isPageStarted;
  bool m_ignorePage;

  CDRPage m_page;
  unsigned m_pageIndex;
  CDRFillStyle m_currentFillStyle;
  unsigned m_currentFillStyleId;
  CDRLineStyle m_currentLineStyle;
  unsigned m_spnd;
  unsigned m_lastPlainSpnd; // 最近一个页面对象（非 clpt 内容）的 spnd
  unsigned m_currentObjectLevel, m_currentGroupLevel, m_currentVectLevel, m_currentPageLevel, m_currentStyleId;
  CDRImage m_currentImage;
  const std::vector<CDRTextLine> *m_currentText;
  CDRBox m_currentBBox;
  CDRBox m_currentTextBox;

  CDRPath m_currentPath;
  CDRTransforms m_currentTransforms;
  CDRTransforms m_fillTransforms;
  std::unique_ptr<CDRPolygon> m_polygon;
  bool m_isInPolygon;
  bool m_isInSpline;
  std::stack<CDROutputElementList> *m_outputElementsStack;
  std::stack<CDROutputElementList> m_contentOutputElementsStack;
  std::stack<CDROutputElementList> m_fillOutputElementsStack;
  std::queue<CDROutputElementList> *m_outputElementsQueue;
  std::queue<CDROutputElementList> m_contentOutputElementsQueue;
  std::queue<CDROutputElementList> m_fillOutputElementsQueue;
  std::stack<unsigned> m_groupLevels;
  std::stack<CDRTransforms> m_groupTransforms;
  CDRSplineData m_splineData;
  double m_fillOpacity;
  double m_fillTrStart;
  double m_fillTrEnd;
  bool m_reverseOrder;
  bool m_lastPushedStack; // 最近一次入队的图元进了 stack 还是 queue（CDR_XF_RETRO 用）

  // PowerClip direct drawing (CDRParserState::m_clptDirect), see above.
  int m_fillBigImage = 0;
  bool m_vectCanvasSet;
  CDRBox m_vectCanvas;
  unsigned m_clptAssignedPage;
  bool m_vectIsClpt;
  CDRBox m_clptFrameGuess;
  bool m_clptFrameGuessSet;
  // 普通 vect 列表（非 clpt）紧跟容器对象时的容器框。libcdr 不认这种 PowerClip，
  // 内容会掉进 orphan 流程；记下容器框让渲染侧能把它裁回容器形状里。
  CDRBox m_orphanFrame;
  bool m_orphanFrameSet;
  // 最近一个页面级对象（不在 vect 里）的包围盒。容器对象的 bbox 记录有时排在
  // 它自己的 vect 列表后面，这时 collectVect 时刻 m_currentBBox 还是空的。
  CDRBox m_lastPlainBBox;
  bool m_lastPlainBBoxSet;
  // 延迟认领容器框：clpt 内容 id -> 容器对象 id。容器对象的 bbox 记录排在
  // 它自己的 vect 列表之后，所以等列表关掉后收到的第一个同 spnd 的页面级
  // bbox 才是容器框（CDR_CLPT_LATE）。
  unsigned m_clptLateVectSpnd;
  unsigned m_clptLateContainerSpnd;
  // 页面级对象 spnd -> 包围盒。v1100 里整页对象的 bbox 记录全部排在 vect
  // 列表之前，等 153 段 clpt 内容依次出现时，容器框早已可用，按 spnd 直接取。
  std::map<unsigned, CDRBox> m_plainBoxBySpnd;
  unsigned m_currentObjSpnd;
  CDRBox m_vectUnion;
  bool m_vectUnionSet;
  unsigned m_orphanDeferredId = 0x70000000u;
  CDRBox m_vectFirstBox;
  bool m_clptHasClip;
  double m_clptClipX, m_clptClipY, m_clptClipW, m_clptClipH;
  // 内容画布 → 容器框 的缩放/平移（有些文件的 clpt 内容自成一套小坐标）
  bool m_clptHasXform;
  double m_clptScale, m_clptDx, m_clptDy;
  std::map<unsigned, std::vector<ClptDeferredUnit> > m_clptDeferred;
  std::vector<ClptDeferredUnit> m_orphanUnits;

  CDRParserState &m_ps;
};

} // namespace libcdr

#endif /* __CDRCOLLECTOR_H__ */
/* vim:set shiftwidth=2 softtabstop=2 expandtab: */

