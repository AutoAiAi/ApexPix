/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 * This file is part of the libcdr project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include "CDRContentCollector.h"

#include <math.h>
#include <string.h>
#include <librevenge/librevenge.h>
#include <libcdr/libcdr.h>
#include "CDROutputElementList.h"
#include "libcdr_utils.h"

#ifndef DUMP_PATTERN
#define DUMP_PATTERN 0
#endif

#ifndef DUMP_VECT
#define DUMP_VECT 0
#endif

namespace libcdr
{
namespace
{

/// True when the (UTF-8) run contains a CJK character, i.e. one that
/// CorelDRAW would draw with the "Asian" text attributes rather than the
/// Latin ones.  See CDRStyle::m_farEastFontSize for why this matters.
bool textContainsCJK(const librevenge::RVNGString &text)
{
  const unsigned char *p = (const unsigned char *)text.cstr();
  if (!p)
    return false;
  while (*p)
  {
    unsigned long code = *p;
    int extra = 0;
    if (code < 0x80)
    {
      ++p;
      continue;
    }
    else if ((code & 0xe0) == 0xc0)
    {
      code &= 0x1f;
      extra = 1;
    }
    else if ((code & 0xf0) == 0xe0)
    {
      code &= 0x0f;
      extra = 2;
    }
    else if ((code & 0xf8) == 0xf0)
    {
      code &= 0x07;
      extra = 3;
    }
    else
    {
      ++p;              // invalid byte: skip it rather than looping forever
      continue;
    }
    ++p;
    for (int i = 0; i < extra; ++i, ++p)
    {
      if ((*p & 0xc0) != 0x80)
        break;
      code = (code << 6) | (unsigned long)(*p & 0x3f);
    }

    if ((code >= 0x2e80 && code <= 0x9fff)      // radicals, kana, Han
        || (code >= 0xac00 && code <= 0xd7af)   // Hangul syllables
        || (code >= 0xf900 && code <= 0xfaff)   // compatibility ideographs
        || (code >= 0xfe30 && code <= 0xfe4f)   // CJK compatibility forms
        || (code >= 0xff00 && code <= 0xffef))  // fullwidth forms
      return true;
  }
  return false;
}

/// Move the number into [0;1] range.
void normalize(double &d)
{
  if (d < 0.0)
  {
    const double n = d + static_cast<unsigned long>(-d) + 1.0;
    if ((n < 0.0) || (n > 1.0))
      d = 0.0; // The number was too big, thus rounded. Just pick a value.
    else
      d = n;
  }
  if (d > 1.0)
  {
    const double n = d - static_cast<unsigned long>(d);
    if ((n < 0.0) || (n > 1.0))
      d = 0.0; // The number was too big, thus rounded. Just pick a value.
    else
      d = n;
  }
}

void normalizeAngle(double &angle)
{
  angle = fmod(angle, 360);
  if (angle < 0)
    angle += 360;
}

}
}

libcdr::CDRContentCollector::CDRContentCollector(libcdr::CDRParserState &ps, librevenge::RVNGDrawingInterface *painter,
                                                 bool reverseOrder)
  : m_painter(painter), m_isDocumentStarted(false), m_isPageProperties(false), m_isPageStarted(false),
    m_ignorePage(false), m_page(ps.m_pages[0]), m_pageIndex(0), m_currentFillStyle(), m_currentLineStyle(),
    m_spnd(0), m_lastPlainSpnd(0), m_currentObjectLevel(0), m_currentGroupLevel(0), m_currentVectLevel(0), m_currentPageLevel(0),
    m_currentStyleId(0), m_currentImage(), m_currentText(nullptr), m_currentBBox(), m_currentTextBox(), m_currentPath(),
    m_currentTransforms(), m_fillTransforms(), m_polygon(), m_isInPolygon(false), m_isInSpline(false),
    m_outputElementsStack(nullptr), m_contentOutputElementsStack(), m_fillOutputElementsStack(),
    m_outputElementsQueue(nullptr), m_contentOutputElementsQueue(), m_fillOutputElementsQueue(),
    m_groupLevels(), m_groupTransforms(), m_splineData(), m_fillOpacity(1.0), m_fillTrStart(1.0), m_fillTrEnd(1.0), m_reverseOrder(reverseOrder), m_lastPushedStack(false),
    m_currentFillStyleId(0),
    m_vectCanvasSet(false), m_vectCanvas(), m_clptAssignedPage((unsigned)-1),
    m_vectIsClpt(false), m_clptFrameGuess(), m_clptFrameGuessSet(false), m_clptHasClip(false), m_clptClipX(0.0), m_clptClipY(0.0), m_clptClipW(0.0), m_clptClipH(0.0),
    m_orphanFrame(), m_orphanFrameSet(false), m_lastPlainBBox(), m_lastPlainBBoxSet(false),
    m_clptLateVectSpnd(0), m_clptLateContainerSpnd(0), m_plainBoxBySpnd(), m_currentObjSpnd(0), m_vectUnion(), m_vectUnionSet(false), m_vectFirstBox(),
    m_clptDeferred(),
    m_ps(ps)
{
  m_outputElementsStack = &m_contentOutputElementsStack;
  m_outputElementsQueue = &m_contentOutputElementsQueue;
}

libcdr::CDRContentCollector::~CDRContentCollector()
{
  if (m_isPageStarted)
    _endPage();
  if (m_isDocumentStarted)
    _endDocument();
}

void libcdr::CDRContentCollector::_startDocument()
{
  if (m_isDocumentStarted)
    return;
  librevenge::RVNGPropertyList propList;
  if (m_painter)
    m_painter->startDocument(propList);
  m_isDocumentStarted = true;
}

void libcdr::CDRContentCollector::_endDocument()
{
  if (!m_isDocumentStarted)
    return;
  if (m_isPageStarted)
    _endPage();
  if (m_painter)
    m_painter->endDocument();
  m_isDocumentStarted = false;
}

void libcdr::CDRContentCollector::_startPage(double width, double height)
{
  if (m_ignorePage)
    return;
  if (!m_isDocumentStarted)
    _startDocument();
  librevenge::RVNGPropertyList propList;
  propList.insert("svg:width", width);
  propList.insert("svg:height", height);
  if (m_painter)
    m_painter->startPage(propList);
  m_isPageStarted = true;
}

void libcdr::CDRContentCollector::_endPage()
{
  if (!m_isPageStarted)
    return;
  while (!m_contentOutputElementsStack.empty())
  {
    m_contentOutputElementsStack.top().draw(m_painter);
    m_contentOutputElementsStack.pop();
  }
  while (!m_contentOutputElementsQueue.empty())
  {
    m_contentOutputElementsQueue.front().draw(m_painter);
    m_contentOutputElementsQueue.pop();
  }
  if (!m_ps.m_clptDryRun)
  {
    // PowerClip content assigned to this page is drawn on top of the
    // regular page content, clipped to its container object.
    unsigned pageIndex = m_pageIndex ? m_pageIndex - 1 : 0;
    auto iter = m_clptDeferred.find(pageIndex);
    if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[defer] page=%u has=%d units=%lu painter=%d\n", pageIndex,
              (int)(iter != m_clptDeferred.end()),
              (unsigned long)(iter != m_clptDeferred.end() ? iter->second.size() : 0),
              m_painter ? 1 : 0);
    if (iter != m_clptDeferred.end())
    {
      for (const auto &unit : iter->second)
      {
        // 这一份内容已经被某个 10 号填充（矢量填充）用过了，不能再画一遍
        if (!unit.spnd || m_ps.m_usedVectIds.count(unit.spnd))
          continue;
        if (m_painter)
        {
          librevenge::RVNGPropertyList clipProps;
          if (unit.hasClip)
          {
            clipProps.insert("librevenge:clip-x", unit.clipX);
            clipProps.insert("librevenge:clip-y", unit.clipY);
            clipProps.insert("librevenge:clip-width", unit.clipW);
            clipProps.insert("librevenge:clip-height", unit.clipH);
          }
          // 段落标记：渲染侧据此知道这是第几段 PowerClip 内容（坐标和页面
          // 不一致时可以按图元包围盒自己落框）
          clipProps.insert("cdr:unit", (int)unit.spnd);
          m_painter->startLayer(clipProps);
        }
        for (const auto &outputList : unit.lists)
          outputList.draw(m_painter);
        if (m_painter)
          m_painter->endLayer();
      }
      m_clptDeferred.erase(iter);
    }
  }
  if (m_painter && !m_orphanUnits.empty())
  {
    if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[defer] orphan units=%lu\n", (unsigned long)m_orphanUnits.size());
    for (const auto &unit : m_orphanUnits)
    {
      librevenge::RVNGPropertyList clipProps;
      clipProps.insert("cdr:unit", (int)unit.spnd);
      if (unit.hasFrame)
      {
        clipProps.insert("cdr:frame-x", unit.frameX);
        clipProps.insert("cdr:frame-y", unit.frameY);
        clipProps.insert("cdr:frame-width", unit.frameW);
        clipProps.insert("cdr:frame-height", unit.frameH);
      }
      m_painter->startLayer(clipProps);
      for (const auto &outputList : unit.lists)
        outputList.draw(m_painter);
      m_painter->endLayer();
    }
    m_orphanUnits.clear();
  }
  if (m_painter && (getenv("CDR_CLPT_FRAME") || getenv("CDR_CLPT_LATE") || getenv("CDR_CLPT_CONTENT")))
  {
    // PowerClip（以及其它没有被 10 号填充引用的 vect 内容）：libcdr 已经把它
    // 转成一份内联 SVG 存在 m_vects 里，但页面没有任何消费者。这里按容器框
    // （m_clptFrame，页面坐标）把它当一张图片贴回页面——老版文件没有 canvas
    // 记录，以前按 canvas 贴会落到页面左上、尺寸也不对。
    // CDR_CLPT_IMG=1 时连没有容器框的也按原 canvas 贴（旧行为，供对照）。
    const bool paintAll = getenv("CDR_CLPT_IMG") != nullptr;
    if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[clpt] FRAME mode: vects=%lu used=%lu frames=%lu boxes=%lu painter=%d page=%u\n",
              (unsigned long)m_ps.m_vects.size(), (unsigned long)m_ps.m_usedVectIds.size(),
              (unsigned long)m_ps.m_clptFrame.size(), (unsigned long)m_ps.m_vectBoxes.size(),
              m_painter ? 1 : 0, m_pageIndex);
    if (getenv("CDR_DEBUG_VECT"))
      for (size_t i = 0; i < m_ps.m_pages.size(); i++)
        fprintf(stderr, "[clpt] page[%lu] %.1fx%.1f off=(%.1f,%.1f)\n", (unsigned long)i,
                m_ps.m_pages[i].width, m_ps.m_pages[i].height,
                m_ps.m_pages[i].offsetX, m_ps.m_pages[i].offsetY);
    // CDR_CLPT_UNIONFIT=1：把所有 clpt 内容框的并集整体铺进页面（等比 cover）。
    // 老版文件里内容是一套局部坐标、容器框缺失，用并集反推整体变换。
    CDRBox unionBox;
    bool haveUnion = false;
    // CDR_CLPT_BIGONLY：整幅插画其实就是一个自洽的 SVG（viewBox 覆盖全部内容），
    // 其余 150 多段是它内部的子分组。只画最大的那一段，按页面 fit 贴。
    unsigned bigVectId = 0;
    if (getenv("CDR_CLPT_BIGONLY"))
    {
      double bestArea = 0.0;
      for (auto &vb : m_ps.m_vectContent)
      {
        if (m_ps.m_usedVectIds.count(vb.first)) continue;
        const CDRBox &b = vb.second;
        const double area = b.getWidth() * b.getHeight();
        if (area > bestArea)
        {
          bestArea = area;
          bigVectId = vb.first;
          unionBox = b;
          haveUnion = true;
        }
      }
      if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr, "[clpt] BIGONLY id=%u (%.2f,%.2f %.2fx%.2f)\n", bigVectId,
                unionBox.getMinX(), unionBox.getMinY(), unionBox.getWidth(),
                unionBox.getHeight());
    }
    if (getenv("CDR_CLPT_PAGEFIT"))
    {
      // 没有容器框时：把所有未被引用的 vect 内容框求并集，再整体等比 cover 到页面。
      // 北国风情画这类文件里容器就是整页形状，内容坐标系却大出页面一截。
      for (auto &vb : m_ps.m_vectBoxes)
      {
        if (m_ps.m_usedVectIds.count(vb.first)) continue;
        CDRBox b = vb.second;
        if (getenv("CDR_CLPT_CONTENT"))
        {
          auto cIter = m_ps.m_vectContent.find(vb.first);
          if (cIter != m_ps.m_vectContent.end() && cIter->second.getWidth() > 0.0 &&
              cIter->second.getHeight() > 0.0)
            b = cIter->second;
        }
        if (b.getWidth() <= 0.0 || b.getHeight() <= 0.0) continue;
        if (!haveUnion) { unionBox = b; haveUnion = true; }
        else
        {
          const double x0 = std::min(unionBox.getMinX(), b.getMinX());
          const double y0 = std::min(unionBox.getMinY(), b.getMinY());
          const double x1 = std::max(unionBox.getMinX() + unionBox.getWidth(), b.getMinX() + b.getWidth());
          const double y1 = std::max(unionBox.getMinY() + unionBox.getHeight(), b.getMinY() + b.getHeight());
          unionBox = CDRBox(x0, y0, x1, y1);
        }
      }
      if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr, "[clpt] PAGEFIT union=(%.2f,%.2f %.2fx%.2f)\n", unionBox.getMinX(),
                unionBox.getMinY(), unionBox.getWidth(), unionBox.getHeight());
    }
    if (getenv("CDR_CLPT_UNIONFIT"))
    {
      for (auto &fr : m_ps.m_clptFrame)
      {
        if (m_ps.m_usedVectIds.count(fr.first))
          continue;
        const CDRBox &b = fr.second;
        if (b.getWidth() <= 0.0 || b.getHeight() <= 0.0)
          continue;
        if (!haveUnion)
        {
          unionBox = b;
          haveUnion = true;
        }
        else
        {
          const double x0 = std::min(unionBox.getMinX(), b.getMinX());
          const double y0 = std::min(unionBox.getMinY(), b.getMinY());
          const double x1 = std::max(unionBox.getMinX() + unionBox.getWidth(), b.getMinX() + b.getWidth());
          const double y1 = std::max(unionBox.getMinY() + unionBox.getHeight(), b.getMinY() + b.getHeight());
          unionBox = CDRBox(x0, y0, x1, y1);
        }
      }
    }
    for (auto &vectIter : m_ps.m_vects)
    {
      if (m_ps.m_usedVectIds.count(vectIter.first))
        continue;
      if (bigVectId && vectIter.first != bigVectId)
        continue;
      // 第一段内容常常就是「整幅插画自己」的 SVG（尺寸等于全部内容并集），
      // 它和下面 150 多段是重复的；再叠一遍只会把它按整页放大糊上去。
      if (getenv("CDR_CLPT_DROPBIG") && haveUnion && unionBox.getWidth() > 0.0)
      {
        auto ci = m_ps.m_vectContent.find(vectIter.first);
        if (ci != m_ps.m_vectContent.end() &&
            ci->second.getWidth() * ci->second.getHeight() >=
                unionBox.getWidth() * unionBox.getHeight() * 0.5)
          continue;
      }
      CDRBox box;
      bool haveBox = false;
      auto frameIter = m_ps.m_clptFrame.find(vectIter.first);
      if (frameIter != m_ps.m_clptFrame.end() && frameIter->second.getWidth() > 0.0 &&
          frameIter->second.getHeight() > 0.0)
      {
        box = frameIter->second;
        haveBox = true;
      }
      else if (paintAll || getenv("CDR_CLPT_PAGEFIT"))
      {
        if (getenv("CDR_CLPT_CONTENT"))
        {
          // 用「这段内容自己的图元并集」当落框，比第一个图元的框准得多
          auto cIter = m_ps.m_vectContent.find(vectIter.first);
          if (cIter != m_ps.m_vectContent.end())
          {
            box = cIter->second;
            haveBox = box.getWidth() > 0 && box.getHeight() > 0;
          }
        }
        if (!haveBox)
        {
          auto boxIter = m_ps.m_vectBoxes.find(vectIter.first);
          if (boxIter == m_ps.m_vectBoxes.end())
            continue;
          box = boxIter->second;
          haveBox = box.getWidth() > 0 && box.getHeight() > 0;
        }
      }
      if (!haveBox && getenv("CDR_CLPT_CONTENT"))
      {
        // 老版文件：内容自带一套以页面中心为原点、单位=英寸的坐标，容器框根本没
        // 存下来。每段内容自己所有图元包围盒的并集就是它的实际落位。
        auto cIter = m_ps.m_vectContent.find(vectIter.first);
        if (cIter != m_ps.m_vectContent.end() && !m_ps.m_pages.empty())
        {
          const CDRBox &c = cIter->second;
          const unsigned pi = m_pageIndex ? m_pageIndex - 1 : 0;
          const CDRPage &pg = m_ps.m_pages[pi < m_ps.m_pages.size() ? pi : m_ps.m_pages.size() - 1];
          const double unit = 72.0;
          const double halfW = (pg.width / unit) * 0.5;
          const double halfH = (pg.height / unit) * 0.5;
          const double y0 = getenv("CDR_CLPT_NOFLIPY") ? c.getMinY()
                                                      : (-c.getMinY() - c.getHeight());
          box = CDRBox((c.getMinX() + halfW) * unit, (y0 + halfH) * unit,
                       (c.getMinX() + c.getWidth() + halfW) * unit,
                       (y0 + c.getHeight() + halfH) * unit);
          haveBox = true;
          if (getenv("CDR_DEBUG_VECT"))
            fprintf(stderr, "[clpt] content box id=%u (%.1f,%.1f %.1fx%.1f)\n", vectIter.first,
                    box.getMinX(), box.getMinY(), box.getWidth(), box.getHeight());
        }
      }
      if (!haveBox)
        continue;
      // 老版文件的 clpt 内容整套活在一个"英寸尺度"的局部坐标系里（对象框都是
      // 0.4,-2.9 这种，生成的 SVG 头也是 width="9.7392in"），页面尺寸却是 pt。
      // CDR_CLPT_LOCAL2PAGE=1 时按「原点在页面中心、1 单位 = 1cm」换算；
      // CDR_CLPT_UNIT_IN=1 时按「原点在页面中心、1 单位 = 1 英寸」换算（实测更准）。
      if (getenv("CDR_CLPT_LOCAL2PAGE") || getenv("CDR_CLPT_UNIT_IN"))
      {
        const unsigned pi = m_pageIndex ? m_pageIndex - 1 : 0;
        if (!m_ps.m_pages.empty())
        {
          const CDRPage &pg = m_ps.m_pages[pi < m_ps.m_pages.size() ? pi : m_ps.m_pages.size() - 1];
          // 页面尺寸在 v1100 里就是英寸（8.3x11.7），offset 是页面左下角。
          // 内容坐标 y 向上，页面坐标 y 向下，所以纵向要翻过来。
          const bool inches = pg.width < 40.0;
          const double s = inches ? 72.0 : 1.0;
          const double topY = pg.offsetY + pg.height;
          box = CDRBox((box.getMinX() - pg.offsetX) * s,
                       (topY - box.getMinY() - box.getHeight()) * s,
                       (box.getMinX() + box.getWidth() - pg.offsetX) * s,
                       (topY - box.getMinY()) * s);
        }
      }
      if (haveUnion)
      {
        const unsigned pi = m_pageIndex ? m_pageIndex - 1 : 0;
        if (!m_ps.m_pages.empty())
        {
          const CDRPage &pg = m_ps.m_pages[pi < m_ps.m_pages.size() ? pi : m_ps.m_pages.size() - 1];
          const double s = getenv("CDR_CLPT_FITMIN")
                               ? std::min(pg.width / unionBox.getWidth(),
                                          pg.height / unionBox.getHeight())
                               : std::max(pg.width / unionBox.getWidth(),
                                          pg.height / unionBox.getHeight());
          const double ox = (pg.width - unionBox.getWidth() * s) * 0.5;
          const double oy = (pg.height - unionBox.getHeight() * s) * 0.5;
          // 页面尺寸和内容框在这个文件里都是英寸；渲染侧会再按 72 换算成页面 pt
          const double k = 1.0;
          box = CDRBox(((box.getMinX() - unionBox.getMinX()) * s + ox) * k,
                       ((box.getMinY() - unionBox.getMinY()) * s + oy) * k,
                       ((box.getMinX() - unionBox.getMinX()) * s + ox + box.getWidth() * s) * k,
                       ((box.getMinY() - unionBox.getMinY()) * s + oy + box.getHeight() * s) * k);
        }
      }
      librevenge::RVNGPropertyList props;
      props.insert("svg:x", box.getMinX());
      props.insert("svg:y", box.getMinY());
      props.insert("svg:width", box.getWidth());
      props.insert("svg:height", box.getHeight());
      props.insert("librevenge:mime-type", "image/svg+xml");
      props.insert("office:binary-data", vectIter.second);
      // 已经换算成页面坐标，渲染侧不要按 PowerClip 段落再落框（否则会被
      // 「没框不画」直接跳过——北国风情画 144 段内容就是这样整页丢失的）
      props.insert("cdr:as-is", 1);
      m_painter->drawGraphicObject(props);
      if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr, "[clpt] paint vect id=%u at (%.1f,%.1f %.1fx%.1f)\n",
                vectIter.first, box.getMinX(), box.getMinY(), box.getWidth(), box.getHeight());
    }
  }
  if (m_painter)
    m_painter->endPage();
  m_isPageStarted = false;
}

void libcdr::CDRContentCollector::collectPage(unsigned level)
{
  m_isPageProperties = true;
  m_ignorePage = false;
  m_currentPageLevel = level;
  m_page = m_ps.m_pages[m_pageIndex++];
}

void libcdr::CDRContentCollector::collectObject(unsigned level)
{
  if (!m_isPageStarted && !m_currentVectLevel && !m_ignorePage)
    _startPage(m_page.width, m_page.height);
  m_currentObjectLevel = level;
  m_currentFillStyle = CDRFillStyle();
  m_currentLineStyle = CDRLineStyle();
  m_currentStyleId = 0;
  m_currentBBox = CDRBox();
}

void libcdr::CDRContentCollector::collectGroup(unsigned level)
{
  if (!m_isPageStarted && !m_currentVectLevel && !m_ignorePage)
    _startPage(m_page.width, m_page.height);
  CDROutputElementList outputElement;
  if (m_reverseOrder)
  {
    // Since the CDR objects are drawn in reverse order, reverse the logic of groups too
    outputElement.addEndGroup();
    m_outputElementsStack->push(outputElement);
  }
  else
  {
    librevenge::RVNGPropertyList propList;
    outputElement.addStartGroup(propList);
    m_outputElementsQueue->push(outputElement);
  }
  m_groupLevels.push(level);
  m_groupTransforms.push(CDRTransforms());
}

void libcdr::CDRContentCollector::collectVect(unsigned level)
{
  if (getenv("CDR_DEBUG_VECT"))
    fprintf(stderr, "[vect] start level=%u obj=%u grp=%zu page=%u\n", level,
            m_currentObjectLevel, m_groupLevels.size(), m_currentPageLevel);
  // clpt 列表紧跟在它的容器对象后面，此刻 m_currentBBox 就是容器框（页面坐标）。
  // 记下来当作这段内容的落框位置——老版文件没有 canvas 记录，全靠它。
  m_vectIsClpt = m_pendingClpt;
  m_pendingClpt = false;
  m_clptFrameGuessSet = false;
  m_clptLateVectSpnd = 0;
  m_clptLateContainerSpnd = m_vectIsClpt ? m_lastPlainSpnd : 0;
  m_vectUnion = CDRBox();
  m_vectUnionSet = false;
  if (m_vectIsClpt && m_currentBBox.getWidth() > 0.0 && m_currentBBox.getHeight() > 0.0)
  {
    m_clptFrameGuess = m_currentBBox;
    m_clptFrameGuessSet = true;
    if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[clpt] guess frame=(%.1f,%.1f %.1fx%.1f)\n", m_clptFrameGuess.getMinX(),
              m_clptFrameGuess.getMinY(), m_clptFrameGuess.getWidth(),
              m_clptFrameGuess.getHeight());
  }
  // 普通 vect 列表同样紧跟在它的容器对象后面。libcdr 不认这种 PowerClip，内容
  // 会掉进 orphan 流程（足球的六边形网格、扇子的荷花），以前整段丢掉。这里把
  // 容器框记下来，渲染侧据此把内容裁回容器形状里——内容本身就在页坐标里，
  // 只裁不缩放。只认最外层 vect，嵌套的子列表不要覆盖。
  if (m_currentVectLevel == 0)
  {
    m_orphanFrameSet = false;
    const CDRBox &src = (m_currentBBox.getWidth() > 0.0 && m_currentBBox.getHeight() > 0.0)
                            ? m_currentBBox
                            : (m_lastPlainBBoxSet ? m_lastPlainBBox : m_currentBBox);
    if (src.getWidth() > 0.0 && src.getHeight() > 0.0)
    {
      m_orphanFrame = src;
      m_orphanFrameSet = true;
      if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr, "[orphan] frame guess=(%.1f,%.1f %.1fx%.1f) fromCur=%d\n", m_orphanFrame.getMinX(),
                m_orphanFrame.getMinY(), m_orphanFrame.getWidth(), m_orphanFrame.getHeight(),
                (int)(m_currentBBox.getWidth() > 0.0));
    }
    else if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[orphan] frame guess EMPTY bbox=(%.1f,%.1f %.1fx%.1f) lastPlain=%d\n",
              m_currentBBox.getMinX(), m_currentBBox.getMinY(), m_currentBBox.getWidth(),
              m_currentBBox.getHeight(), (int)m_lastPlainBBoxSet);
  }
  else if (getenv("CDR_DEBUG_VECT"))
    fprintf(stderr, "[orphan] frame guess skipped (nested vectLevel=%u)\n", m_currentVectLevel);
  m_currentVectLevel = level;
  m_outputElementsStack = &m_fillOutputElementsStack;
  m_outputElementsQueue = &m_fillOutputElementsQueue;
  m_vectCanvasSet = false;
  m_vectCanvas = CDRBox();
  m_clptAssignedPage = (unsigned)-1;
  m_clptHasClip = false;
  m_clptClipX = m_clptClipY = m_clptClipW = m_clptClipH = 0.0;
  m_clptHasXform = false;
  m_clptScale = 1.0;
  m_clptDx = m_clptDy = 0.0;
  if (!m_ps.m_clptDirect)
  {
    // In direct mode the clpt content is emitted in page space with the
    // parameters of its owning page, so m_page must be preserved here.
    m_page.width = 0.0;
    m_page.height = 0.0;
    m_page.offsetX = 0.0;
    m_page.offsetY = 0.0;
  }
}

void libcdr::CDRContentCollector::collectFlags(unsigned flags, bool considerFlags)
{
  if (m_isPageProperties && !(flags & 0x00ff0000))
  {
    if (!m_isPageStarted)
      _startPage(m_page.width, m_page.height);
  }
  else if (m_isPageProperties && considerFlags)
    m_ignorePage = true;
  m_isPageProperties = false;
}

void libcdr::CDRContentCollector::collectOtherList()
{
//  m_isPageProperties = false;
}

void libcdr::CDRContentCollector::collectPath(const CDRPath &path)
{
  CDR_DEBUG_MSG(("CDRContentCollector::collectPath\n"));
  m_currentPath.appendPath(path);
}

void libcdr::CDRContentCollector::_flushCurrentPath()
{
  CDR_DEBUG_MSG(("CDRContentCollector::_flushCurrentPath\n"));
  if (m_ps.m_clptDryRun)
  {
    // Dry run: no output elements are built, only the object geometry is
    // collected. Just reset the per-object state.
    m_currentPath.clear();
    m_polygon.reset();
    m_isInPolygon = false;
    m_splineData.clear();
    m_isInSpline = false;
    m_currentImage = libcdr::CDRImage();
    m_currentTransforms.clear();
    m_fillTransforms = libcdr::CDRTransforms();
    m_fillOpacity = 1.0;
    m_fillTrStart = 1.0;
    m_fillTrEnd = 1.0;
    m_currentText = nullptr;
    return;
  }
  CDROutputElementList outputElement;
  if (!m_currentPath.empty() || (!m_splineData.empty() && m_isInSpline))
  {
    if (m_polygon && m_isInPolygon)
      m_polygon->create(m_currentPath);
    m_polygon.reset();
    m_isInPolygon = false;
    if (!m_splineData.empty() && m_isInSpline)
      m_splineData.create(m_currentPath);
    m_splineData.clear();
    m_isInSpline = false;
    bool firstPoint = true;
    bool wasMove = false;
    double initialX = 0.0;
    double initialY = 0.0;
    double previousX = 0.0;
    double previousY = 0.0;
    double x = 0.0;
    double y = 0.0;
    librevenge::RVNGPropertyList style;
    _fillProperties(style);
    _lineProperties(style);
    outputElement.addStyle(style);
    m_currentPath.transform(m_currentTransforms);
    // 试验：组变换的作用顺序 / 作用范围（默认行为不变）
    if (!m_groupTransforms.empty() && getenv("CDR_GRP_FIRST"))
      m_currentPath.transform(m_groupTransforms.top());
    if (!m_groupTransforms.empty() && !getenv("CDR_GRP_FIRST"))
      m_currentPath.transform(m_groupTransforms.top());
    if (!m_groupTransforms.empty() && getenv("CDR_GRP_LINEAR"))
    {
      // 只取线性部分（缩放+旋转），不取平移：组矩阵的平移在绝对坐标里会重复叠加
      double ax = 1.0, ay = 0.0, bx = 0.0, by = 1.0;
      m_groupTransforms.top().applyToPoint(ax, ay);
      m_groupTransforms.top().applyToPoint(bx, by);
      m_currentPath.transform(CDRTransform(ax, ay, 0.0, bx, by, 0.0));
    }
    if (!m_groupTransforms.empty() && getenv("CDR_GRP_SCALEONLY"))
    {
      // 只取缩放、不取平移/旋转（组矩阵的平移在绝对坐标里会重复叠加）
      double sx = m_groupTransforms.top().getScaleX();
      double sy = m_groupTransforms.top().getScaleY();
      if (sx > 1e-6 && sy > 1e-6)
        m_currentPath.transform(CDRTransform(sx, 0.0, 0.0, 0.0, sy, 0.0));
    }
    CDRTransform tmpTrafo(1.0, 0.0, -m_page.offsetX, 0.0, 1.0, -m_page.offsetY);
    m_currentPath.transform(tmpTrafo);
    tmpTrafo = CDRTransform(1.0, 0.0, 0.0, 0.0, -1.0, m_page.height);
    m_currentPath.transform(tmpTrafo);

    std::vector<librevenge::RVNGPropertyList> tmpPath;

    librevenge::RVNGPropertyListVector path;
    m_currentPath.writeOut(path);

    bool isPathClosed = m_currentPath.isClosed();

    librevenge::RVNGPropertyListVector::Iter i(path);
    for (i.rewind(); i.next();)
    {
      if (!i()["librevenge:path-action"])
        continue;
      if (i()["svg:x"] && i()["svg:y"])
      {
        bool ignoreM = false;
        x = i()["svg:x"]->getDouble();
        y = i()["svg:y"]->getDouble();
        if (firstPoint)
        {
          initialX = x;
          initialY = y;
          firstPoint = false;
          wasMove = true;
        }
        else if (i()["librevenge:path-action"]->getStr() == "M")
        {
          // This is needed for a good generation of path from polygon
          if (CDR_ALMOST_ZERO(previousX - x) && CDR_ALMOST_ZERO(previousY - y))
            ignoreM = true;
          else
          {
            if (!tmpPath.empty())
            {
              if (!wasMove)
              {
                if ((CDR_ALMOST_ZERO(initialX - previousX) && CDR_ALMOST_ZERO(initialY - previousY)) || isPathClosed)
                {
                  librevenge::RVNGPropertyList node;
                  node.insert("librevenge:path-action", "Z");
                  tmpPath.push_back(node);
                }
              }
              else
                tmpPath.pop_back();
            }
          }

          if (!ignoreM)
          {
            initialX = x;
            initialY = y;
            wasMove = true;
          }

        }
        else
          wasMove = false;

        if (!ignoreM)
        {
          tmpPath.push_back(i());
          previousX = x;
          previousY = y;
        }

      }
      else if (i()["librevenge:path-action"]->getStr() == "Z")
      {
        if (!tmpPath.empty() && tmpPath.back()["librevenge:path-action"] && tmpPath.back()["librevenge:path-action"]->getStr() != "Z")
          tmpPath.push_back(i());
      }
    }
    if (!tmpPath.empty())
    {
      if (!wasMove)
      {
        if ((CDR_ALMOST_ZERO(initialX - previousX) && CDR_ALMOST_ZERO(initialY - previousY)) || isPathClosed)
        {
          if (tmpPath.back()["librevenge:path-action"] && tmpPath.back()["librevenge:path-action"]->getStr() != "Z")
          {
            librevenge::RVNGPropertyList closedPath;
            closedPath.insert("librevenge:path-action", "Z");
            tmpPath.push_back(closedPath);
          }
        }
      }
      else
        tmpPath.pop_back();
    }
    if (!tmpPath.empty())
    {
      librevenge::RVNGPropertyListVector outputPath;
      for (std::vector<librevenge::RVNGPropertyList>::const_iterator iter = tmpPath.begin(); iter != tmpPath.end(); ++iter)
        outputPath.append(*iter);
      librevenge::RVNGPropertyList propList;
      propList.insert("svg:d", outputPath);
      outputElement.addPath(propList);

    }
    m_currentPath.clear();
  }

  if (m_currentImage.getImage().size())
  {
    if (getenv("CDR_DEBUG_BMP"))
      fprintf(stderr, "[bmp] EMIT image bytes=%lu rect=(%.2f,%.2f)-(%.2f,%.2f) level=%u\n",
              (unsigned long)m_currentImage.getImage().size(), m_currentImage.m_x1,
              m_currentImage.m_y1, m_currentImage.m_x2, m_currentImage.m_y2,
              (unsigned)m_currentObjectLevel);
    double cx = m_currentImage.getMiddleX();
    double cy = m_currentImage.getMiddleY();
    double corner1x = m_currentImage.m_x1;
    double corner1y = m_currentImage.m_y1;
    double corner2x = m_currentImage.m_x1;
    double corner2y = m_currentImage.m_y2;
    double corner3x = m_currentImage.m_x2;
    double corner3y = m_currentImage.m_y2;
    m_currentTransforms.applyToPoint(cx, cy);
    m_currentTransforms.applyToPoint(corner1x, corner1y);
    m_currentTransforms.applyToPoint(corner2x, corner2y);
    m_currentTransforms.applyToPoint(corner3x, corner3y);
    if (!m_groupTransforms.empty() && !getenv("CDR_IMG_NOGRP"))
    {
      m_groupTransforms.top().applyToPoint(cx, cy);
      m_groupTransforms.top().applyToPoint(corner1x, corner1y);
      m_groupTransforms.top().applyToPoint(corner2x, corner2y);
      m_groupTransforms.top().applyToPoint(corner3x, corner3y);
    }
    CDRTransform tmpTrafo(1.0, 0.0, -m_page.offsetX, 0.0, 1.0, -m_page.offsetY);
    tmpTrafo.applyToPoint(cx, cy);
    tmpTrafo.applyToPoint(corner1x, corner1y);
    tmpTrafo.applyToPoint(corner2x, corner2y);
    tmpTrafo.applyToPoint(corner3x, corner3y);
    tmpTrafo = CDRTransform(1.0, 0.0, 0.0, 0.0, -1.0, m_page.height);
    tmpTrafo.applyToPoint(cx, cy);
    tmpTrafo.applyToPoint(corner1x, corner1y);
    tmpTrafo.applyToPoint(corner2x, corner2y);
    tmpTrafo.applyToPoint(corner3x, corner3y);
    bool flipX(m_currentTransforms.getFlipX());
    bool flipY(m_currentTransforms.getFlipY());
    double width = sqrt((corner2x - corner3x)*(corner2x - corner3x) + (corner2y - corner3y)*(corner2y - corner3y));
    double height = sqrt((corner2x - corner1x)*(corner2x - corner1x) + (corner2y - corner1y)*(corner2y - corner1y));
    double rotate = atan2(corner3y-corner2y, corner3x-corner2x);

    librevenge::RVNGPropertyList propList;

    propList.insert("svg:x", cx - width / 2.0);
    propList.insert("svg:width", width);
    propList.insert("svg:y", cy - height / 2.0);
    propList.insert("svg:height", height);

    if (flipX)
    {
      propList.insert("draw:mirror-horizontal", true);
      rotate = M_PI - rotate;
    }
    if (flipY)
    {
      propList.insert("draw:mirror-vertical", true);
      rotate *= -1.0;
    }

    while (rotate < 0.0)
      rotate += 2.0*M_PI;
    while (rotate > 2.0*M_PI)
      rotate -= 2.0*M_PI;

    if (!CDR_ALMOST_ZERO(rotate))
      propList.insert("librevenge:rotate", rotate * 180 / M_PI, librevenge::RVNG_GENERIC);

    propList.insert("librevenge:mime-type", "image/bmp");
    propList.insert("office:binary-data", m_currentImage.getImage());
    if (m_outputElementsStack == &m_fillOutputElementsStack && m_currentImage.getImage().size() > 8000000u && fabs(m_currentImage.m_x2 - m_currentImage.m_x1) < 0.05 && fabs(m_currentImage.m_y2 - m_currentImage.m_y1) < 0.05)
      ++m_fillBigImage;
    outputElement.addGraphicObject(propList);
  }
  if (m_currentText && !m_currentText->empty())
  {
    double x1 = m_currentTextBox.m_x;
    double y1 = m_currentTextBox.m_y;
    double x2 = m_currentTextBox.m_x + m_currentTextBox.m_w;
    double y2 = m_currentTextBox.m_y - m_currentTextBox.m_h;
    if (!CDR_ALMOST_ZERO(m_currentTextBox.m_h) && !CDR_ALMOST_ZERO(m_currentTextBox.m_w))
    {
      m_currentTransforms.applyToPoint(x1, y1);
      m_currentTransforms.applyToPoint(x2, y2);
      if (!m_groupTransforms.empty())
      {
        m_groupTransforms.top().applyToPoint(x1, y1);
        m_groupTransforms.top().applyToPoint(x2, y2);
      }
    }
    else if (!CDR_ALMOST_ZERO(m_currentBBox.getWidth()) && !CDR_ALMOST_ZERO(m_currentBBox.getHeight()))
    {
      y1 = m_currentBBox.getMinY();
      y2 = m_currentBBox.getMinY() + m_currentBBox.getHeight();
      if ((*m_currentText)[0].m_line[0].m_style.m_align == 2) // Center
      {
        x1 = m_currentBBox.getMinX() - m_currentBBox.getWidth() / 4.0;
        x2 = m_currentBBox.getMinX() + (3.0 * m_currentBBox.getWidth() / 4.0);
      }
      else if ((*m_currentText)[0].m_line[0].m_style.m_align == 3) // Right
      {
        x1 = m_currentBBox.getMinX() - m_currentBBox.getWidth() / 2.0;
        x2 = m_currentBBox.getMinX() + m_currentBBox.getWidth() / 2.0;
      }
      else
      {
        x1 = m_currentBBox.getMinX();
        x2 = m_currentBBox.getMinX() + m_currentBBox.getWidth();
      }
    }
    else if (!m_currentTransforms.empty())
    {
      x1 = m_currentTransforms.getTranslateX();
      y1 = m_currentTransforms.getTranslateY();
      x2 = x1;
      y2 = y1;
    }

    CDRTransform tmpTrafo(1.0, 0.0, -m_page.offsetX, 0.0, 1.0, -m_page.offsetY);
    tmpTrafo.applyToPoint(x1, y1);
    tmpTrafo.applyToPoint(x2, y2);
    tmpTrafo = CDRTransform(1.0, 0.0, 0.0, 0.0, -1.0, m_page.height);
    tmpTrafo.applyToPoint(x1, y1);
    tmpTrafo.applyToPoint(x2, y2);
    if (x1 > x2)
      std::swap(x1, x2);
    if (y1 > y2)
      std::swap(y1, y2);

    librevenge::RVNGPropertyList textFrameProps;
    if (getenv("CDR_DEBUG_TEXTW")) {
      bool usedBox = (!CDR_ALMOST_ZERO(m_currentTextBox.m_h) && !CDR_ALMOST_ZERO(m_currentTextBox.m_w));
      fprintf(stderr,
              "[textw] branch=%s boxW=%.2f boxH=%.2f bboxW=%.2f bboxH=%.2f finalW=%.2f finalH=%.2f\n",
              usedBox ? "textBox" : "bbox", m_currentTextBox.m_w, m_currentTextBox.m_h,
              m_currentBBox.getWidth(), m_currentBBox.getHeight(), fabs(x2 - x1), fabs(y2 - y1));
    }
    textFrameProps.insert("svg:width", fabs(x2-x1));
    textFrameProps.insert("svg:height", fabs(y2-y1));
    textFrameProps.insert("svg:x", x1);
    textFrameProps.insert("svg:y", y1);
    textFrameProps.insert("fo:padding-top", 0.0);
    textFrameProps.insert("fo:padding-bottom", 0.0);
    textFrameProps.insert("fo:padding-left", 0.0);
    textFrameProps.insert("fo:padding-right", 0.0);
    outputElement.addStartTextObject(textFrameProps);
    for (const auto &i : *m_currentText)
    {
      const std::vector<CDRText> &currentLine = i.m_line;
      if (currentLine.empty())
        continue;
      librevenge::RVNGPropertyList paraProps;
      bool rtl = false;
      switch (currentLine[0].m_style.m_align)
      {
      case 1:  // Left
        if (!rtl)
          paraProps.insert("fo:text-align", "left");
        else
          paraProps.insert("fo:text-align", "end");
        break;
      case 2:  // Center
        paraProps.insert("fo:text-align", "center");
        break;
      case 3:  // Right
        if (!rtl)
          paraProps.insert("fo:text-align", "end");
        else
          paraProps.insert("fo:text-align", "left");
        break;
      case 4:  // Full justify
        paraProps.insert("fo:text-align", "justify");
        break;
      case 5:  // Force justify
        paraProps.insert("fo:text-align", "full");
        break;
      case 0:  // None
      default:
        break;
      }
      outputElement.addOpenParagraph(paraProps);
      for (const auto &j : currentLine)
      {
        if (!j.m_text.empty())
        {
          // Chinese/Japanese/Korean runs carry their own font and size in
          // CorelDRAW; using the Latin attributes for them is what made the
          // panel titles of the test drawing five times too large.
          const bool asian = j.m_style.m_farEastFontSize > 0.0
                             && textContainsCJK(j.m_text);
          librevenge::RVNGPropertyList spanProps;
          const double styleSize = asian ? j.m_style.m_farEastFontSize
                                         : j.m_style.m_fontSize;
          double fontSize = (double)cdr_round(144.0*styleSize) / 2.0;
          spanProps.insert("fo:font-size", fontSize, librevenge::RVNG_POINT);
          const librevenge::RVNGString &fontName =
              (asian && j.m_style.m_farEastFontName.len())
                  ? j.m_style.m_farEastFontName : j.m_style.m_fontName;
          if (fontName.len())
            spanProps.insert("style:font-name", fontName);
          if (j.m_style.m_fillStyle.fillType != (unsigned short)-1)
            spanProps.insert("fo:color", m_ps.getRGBColorString(j.m_style.m_fillStyle.color1));
          outputElement.addOpenSpan(spanProps);
          outputElement.addInsertText(j.m_text);
          outputElement.addCloseSpan();
        }
      }
      outputElement.addCloseParagraph();
    }
    outputElement.addEndTextObject();
  }
  m_currentImage = libcdr::CDRImage();
  if (!outputElement.empty())
  {
    if (m_reverseOrder)
      m_outputElementsStack->push(outputElement);
    else
      m_outputElementsQueue->push(outputElement);
    m_lastPushedStack = (m_reverseOrder != 0);
  }
  m_currentTransforms.clear();
  m_fillTransforms = libcdr::CDRTransforms();
  m_fillOpacity = 1.0;
  m_fillTrStart = 1.0;
  m_fillTrEnd = 1.0;
  m_currentText = nullptr;
}

void libcdr::CDRContentCollector::collectTransform(const CDRTransforms &transforms, bool considerGroupTransform)
{
  if (getenv("CDR_DEBUG_TRAFO"))
  {
    double ax = 1.0, ay = 0.0, bx = 0.0, by = 1.0;
    transforms.applyToPoint(ax, ay);
    transforms.applyToPoint(bx, by);
    fprintf(stderr, "[xt] objLevel=%u groupLevels=%lu consider=%d scale=(%.3f %.3f) trans=(%.2f %.2f) mat=(%.3f %.3f %.3f %.3f)\n",
            (unsigned)m_currentObjectLevel, (unsigned long)m_groupLevels.size(), (int)considerGroupTransform,
            transforms.getScaleX(), transforms.getScaleY(), transforms.getTranslateX(), transforms.getTranslateY(),
            ax, ay, bx, by);
  }
  if (getenv("CDR_XF_RETRO2"))
  {
    // 假设：trfd 是「紧跟在上一个图元之后」的，变换属于刚刚画完的那个对象。
    // 那就把它补到队尾那个待画图元上，不再存进 m_currentTransforms（那会把它
    // 留给下一个对象，形成整体错位一格）。
    double ox2 = m_page.offsetX, H2 = m_page.height;
    double tx2 = 0.0, ty2 = 0.0, ax2 = 1.0, ay2 = 0.0, bx2 = 0.0, by2 = 1.0;
    transforms.applyToPoint(tx2, ty2);
    transforms.applyToPoint(ax2, ay2);
    transforms.applyToPoint(bx2, by2);
    const double a2 = ax2 - tx2, c2 = ay2 - ty2, b2 = bx2 - tx2, d2 = by2 - ty2;
    const double n0 = a2, n1 = -b2, p0 = a2 * ox2 + b2 * H2 + tx2 - ox2;
    const double n3 = -c2, n4 = d2, p1 = H2 - (c2 * ox2 + d2 * H2 + ty2);
    if (m_lastPushedStack)
    {
      if (!m_contentOutputElementsStack.empty())
        m_contentOutputElementsStack.top().transformPaths(n0, n1, p0, n3, n4, p1);
    }
    else if (!m_contentOutputElementsQueue.empty())
      m_contentOutputElementsQueue.back().transformPaths(n0, n1, p0, n3, n4, p1);
    return;
  }
  if (m_currentObjectLevel && !getenv("CDR_NO_OBJTRAFO"))
    m_currentTransforms = transforms;
  else if (!m_groupLevels.empty() && considerGroupTransform)
    m_groupTransforms.top() = transforms;
  else if (!m_groupLevels.empty() && getenv("CDR_GRP_ALWAYS"))
  {
    // 试验：v1100 里大部分「组内联变换」记录的 consider 是 0，按老逻辑直接被丢掉，
    // 对象既不缩放也不旋转（软盘的四张盘本该 scale 0.495 + 旋转 -30°）。
    m_groupTransforms.top() = transforms;
  }
  else if (getenv("CDR_XF_RETRO") && !m_currentObjectLevel)
  {
    // trfd 排在 loda 之后，图元已经进了待画队列（page 末尾才真正画出去）。
    // 这里把队列里那批路径的坐标改写一遍，等于「补上迟到的变换」。
    double ox = m_page.offsetX, H = m_page.height;
    double tx = 0.0, ty = 0.0, ax = 1.0, ay = 0.0, bx = 0.0, by = 1.0;
    transforms.applyToPoint(tx, ty);
    transforms.applyToPoint(ax, ay);
    transforms.applyToPoint(bx, by);
    const double a = ax - tx, c = ay - ty, b = bx - tx, d = by - ty;
    // 队列里的坐标已经做过 (x-ox, H-y) 翻转，矩阵要换算到同一个坐标系：
    // M' = F·M·F⁻¹
    const double m0 = a;
    const double m1 = -b;
    const double t0 = a * ox + b * H + tx - ox;
    const double m3 = -c;
    const double m4 = d;
    const double t1 = H - (c * ox + d * H + ty);
    if (getenv("CDR_DEBUG_TRAFO"))
      fprintf(stderr, "[retro] a=%.3f b=%.3f c=%.3f d=%.3f tx=%.2f ty=%.2f stack=%d\n",
              a, b, c, d, tx, ty, (int)m_lastPushedStack);
    if (m_lastPushedStack)
    {
      if (!m_contentOutputElementsStack.empty())
        m_contentOutputElementsStack.top().transformPaths(m0, m1, t0, m3, m4, t1);
    }
    else if (!m_contentOutputElementsQueue.empty())
      m_contentOutputElementsQueue.back().transformPaths(m0, m1, t0, m3, m4, t1);
  }
}

void libcdr::CDRContentCollector::collectFillTransform(const CDRTransforms &fillTrafos)
{
  m_fillTransforms = fillTrafos;
}

void libcdr::CDRContentCollector::collectLevel(unsigned level)
{
  if (level <= m_currentObjectLevel)
  {
    _flushCurrentPath();
    m_currentObjectLevel = 0;
  }
  while (!m_groupLevels.empty() && level <= m_groupLevels.top())
  {
    CDROutputElementList outputElement;
    // since the CDR objects are drawn in reverse order, reverse group marks too
    if (m_reverseOrder)
    {
      librevenge::RVNGPropertyList propList;
      outputElement.addStartGroup(propList);
      m_outputElementsStack->push(outputElement);
    }
    else
    {
      outputElement.addEndGroup();
      m_outputElementsQueue->push(outputElement);
    }
    m_groupLevels.pop();
    m_groupTransforms.pop();
  }
  if (getenv("CDR_DEBUG_VECT") && m_currentVectLevel)
    fprintf(stderr, "[vect] close vect=%u spnd=%u groups=%zu canvasSet=%d dry=%d direct=%d\n",
            m_currentVectLevel, m_spnd, (size_t)m_groupLevels.size(), (int)m_vectCanvasSet,
            (int)m_ps.m_clptDryRun, (int)m_ps.m_clptDirect);
  if (m_currentVectLevel && m_spnd)
  {
    if (m_ps.m_clptDryRun)
    {
      // Dry run of a PowerClip-direct file: record the canvas of this clpt
      // so CDRDocument::parse can assign it to a page.
      m_dryClptCanvases[m_spnd] = m_vectCanvas;
      m_ps.m_clptCanvasBox[m_spnd] = m_vectCanvas;
      if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr, "[clpt] dry canvas id=%u bbox=(%.3f,%.3f)-(%.3f,%.3f)\n",
                m_spnd, m_vectCanvas.getMinX(), m_vectCanvas.getMinY(),
                m_vectCanvas.getMinX() + m_vectCanvas.getWidth(),
                m_vectCanvas.getMinY() + m_vectCanvas.getHeight());
      m_spnd = 0;
    }
    else if (m_ps.m_clptDirect)
    {
      if (!m_fillOutputElementsStack.empty() || !m_fillOutputElementsQueue.empty())
      {
        if (m_clptAssignedPage != (unsigned)-1)
        {
          // No fill style of type 10 references this content, so it would be
          // dropped. Store it to be drawn on top of the page it was assigned
          // to. The stack is drawn top first (reverse push order), the queue
          // front first; keep that order when flattening.
          ClptDeferredUnit unit;
          unit.spnd = m_spnd;
          unit.hasClip = m_clptHasClip;
          unit.clipX = m_clptClipX;
          unit.clipY = m_clptClipY;
          unit.clipW = m_clptClipW;
          unit.clipH = m_clptClipH;
          unit.hasXform = m_clptHasXform;
          unit.scale = m_clptScale;
          unit.dx = m_clptDx;
          unit.dy = m_clptDy;
          while (!m_fillOutputElementsStack.empty())
          {
            unit.lists.push_back(m_fillOutputElementsStack.top());
            m_fillOutputElementsStack.pop();
          }
          while (!m_fillOutputElementsQueue.empty())
          {
            unit.lists.push_back(m_fillOutputElementsQueue.front());
            m_fillOutputElementsQueue.pop();
          }
          if (getenv("CDR_DEBUG_VECT"))
            fprintf(stderr, "[clpt] deferred id=%u -> page=%u lists=%lu clip=%d\n",
                    m_spnd, m_clptAssignedPage, (unsigned long)unit.lists.size(),
                    (int)unit.hasClip);
          m_clptDeferred[m_clptAssignedPage].push_back(std::move(unit));
        }
        m_fillBigImage = 0;
        m_spnd = 0;
      }
    }
    else if (!m_fillOutputElementsStack.empty() || !m_fillOutputElementsQueue.empty())
    {
      librevenge::RVNGStringVector svgOutput;
      librevenge::RVNGSVGDrawingGenerator generator(svgOutput, "");
      librevenge::RVNGPropertyList propList;
      propList.insert("svg:width", m_page.width);
      propList.insert("svg:height", m_page.height);
      generator.startPage(propList);
      while (!m_fillOutputElementsStack.empty())
      {
        m_fillOutputElementsStack.top().draw(&generator);
        m_fillOutputElementsStack.pop();
      }
      while (!m_fillOutputElementsQueue.empty())
      {
        m_fillOutputElementsQueue.front().draw(&generator);
        m_fillOutputElementsQueue.pop();
      }

      generator.endPage();
      if (!svgOutput.empty())
      {
        const char *header =
          "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"no\"?>\n<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\" \"http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd\">\n";
        librevenge::RVNGBinaryData output((const unsigned char *)header, strlen(header));
        output.append((const unsigned char *)svgOutput[0].cstr(), strlen(svgOutput[0].cstr()));
        m_ps.m_vects[m_spnd] = output;
        // 老版文件没有 canvas 记录，用容器框兜底，页面收尾时按这个框把内容贴回去
        if (m_clptFrameGuessSet && getenv("CDR_CLPT_FRAME") &&
            m_ps.m_clptFrame.find(m_spnd) == m_ps.m_clptFrame.end())
          m_ps.m_clptFrame[m_spnd] = m_clptFrameGuess;
        // 记下这份内容的画布框（页面/画布坐标），页面收尾时用来把「没有任何
        // 10 号填充引用过」的 PowerClip 内容当图片贴回页面
        m_ps.m_vectBoxes[m_spnd] = CDRBox(m_page.offsetX, m_page.offsetY,
                                          m_page.offsetX + m_page.width,
                                          m_page.offsetY + m_page.height);
        if (m_vectUnionSet)
        {
          CDRBox uBox = m_vectUnion;
          // 一段内容的真实尺寸就是它生成的 SVG 自己的宽高（英寸）。bbox 窗口里
          // 常常混进相邻对象的框，用并集会把它放大好几倍。CDR_CLPT_SVGSIZE 时
          // 尺寸取 SVG 头，位置取窗口里第一个 bbox 的左上角。
          if (getenv("CDR_CLPT_SVGSIZE"))
          {
            const char *svgText = svgOutput[0].cstr();
            double wIn = 0.0, hIn = 0.0;
            const char *pw = strstr(svgText, "width=\"");
            const char *ph = strstr(svgText, "height=\"");
            if (pw) wIn = atof(pw + 7);
            if (ph) hIn = atof(ph + 8);
            if (wIn > 0.0 && hIn > 0.0)
              uBox = CDRBox(m_vectFirstBox.getMinX(), m_vectFirstBox.getMinY(),
                            m_vectFirstBox.getMinX() + wIn, m_vectFirstBox.getMinY() + hIn);
          }
          m_ps.m_vectContent[m_spnd] = uBox;
          if (getenv("CDR_DEBUG_VECT"))
            fprintf(stderr, "[clpt] content union id=%u (%.3f,%.3f %.3fx%.3f)\n", m_spnd,
                    uBox.getMinX(), uBox.getMinY(), uBox.getWidth(), uBox.getHeight());
          // 这段内容的图元已经吃掉，后面的 bbox 属于下一段
          m_vectUnion = CDRBox();
          m_vectUnionSet = false;
        }
        if (const char *svgDir = getenv("CDR_CLPT_SVG"))
        {
          char path[1024];
          snprintf(path, sizeof(path), "%s/vect%u.svg", svgDir, m_spnd);
          FILE *f = fopen(path, "wb");
          if (f)
          {
            fwrite(output.getDataBuffer(), 1, (size_t)output.size(), f);
            fclose(f);
          }
        }
        if (getenv("CDR_DEBUG_VECT"))
          fprintf(stderr, "[vect] inline stored id=%u svg=%lu bytes canvasSet=%d bbox=(%.2f,%.2f)-(%.2f,%.2f) canvas=(%.2f,%.2f)-(%.2f,%.2f)\n",
                  m_spnd, (unsigned long)svgOutput[0].size(), (int)m_vectCanvasSet,
                  m_page.offsetX, m_page.offsetY,
                  m_page.offsetX + m_page.width, m_page.offsetY + m_page.height,
                  m_vectCanvas.getMinX(), m_vectCanvas.getMinY(),
                  m_vectCanvas.getMinX() + m_vectCanvas.getWidth(),
                  m_vectCanvas.getMinY() + m_vectCanvas.getHeight());
      }
#if DUMP_VECT
      librevenge::RVNGString filename;
      filename.sprintf("vect%.8x.svg", m_spnd);
      FILE *f = fopen(filename.cstr(), "wb");
      if (f)
      {
        const unsigned char *tmpBuffer = m_ps.m_vects[m_spnd].getDataBuffer();
        for (unsigned long k = 0; k < m_ps.m_vects[m_spnd].size(); k++)
          fprintf(f, "%c",tmpBuffer[k]);
        fclose(f);
      }
#endif
      m_spnd = 0;
      m_page.width = 0.0;
      m_page.height = 0.0;
      m_page.offsetX = 0.0;
      m_page.offsetY = 0.0;
    }
    // Anything left in the fill stacks/queues (group markers of the dry run,
    // content of unassigned clpts in direct mode) is discarded.
    while (!m_fillOutputElementsStack.empty())
      m_fillOutputElementsStack.pop();
    while (!m_fillOutputElementsQueue.empty())
      m_fillOutputElementsQueue.pop();
    m_vectCanvasSet = false;
  }
  if (level <= m_currentVectLevel)
  {
    // 非 direct 模式：vect 里“没挂到任何 clpt”的图元（中秋赏月的月亮、
    // 鼠标的条纹底）以前直接丢掉。把它们打包成一段“待落框内容”，交给渲染侧
    // 按容器空框 cover 缩放并裁剪——这正是渲染侧 unit 流程在干的事。
    if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[orphan] close level=%u spnd=%u stack=%lu queue=%lu direct=%d\n", level,
              m_spnd, (unsigned long)m_fillOutputElementsStack.size(),
              (unsigned long)m_fillOutputElementsQueue.size(), (int)m_ps.m_clptDirect);
    if (m_ps.m_clptDirect && !m_ps.m_clptDryRun && (m_fillBigImage == 1 || !getenv("CDR_ORPHAN_NOFLUSH")) && !getenv("CDR_ORPHAN_DIRECT_OFF") &&
        (!m_fillOutputElementsStack.empty() || !m_fillOutputElementsQueue.empty()))
    {
      // 直接绘制模式下，不属于任何 PowerClip 段的流内容（例如刘萍展架左栏顶部
      // 那张场景大图：记录里的框是 (0.01,0.00) 单位框，真实落位靠变换给）以前
      // 原地丢弃。这里按原绘制顺序挂回页面内容，让它们补到页面上。
      // 没有 spnd 的孤立段不能直接塞进「当前页」内容队列：PowerClip 定义段
      // 出现在所有页面之前，塞给当前页会把第 2 页的图错画到第 1 页（安徽省
      // 家具协会.cdr 第 2 页左上的五金图就盖住了第 1 页介绍文字）。
      // 先用 dry run 记下的页面对象框给这段内容的包围盒找容器，找到就把
      // 它作为延迟单元挂到正确的页面并按容器裁剪。
      bool deferredOrphan = false;
      // m_vectUnion 在嵌套 vect 里会被前一段内容污染；孤立段最后一个对象的
      // m_currentBBox 才是它自身的落位框（如五金图 (-2.754,0.847 2.603x1.464)）。
      CDRBox canvas = m_currentBBox;
      if (canvas.getWidth() <= 0.0 || canvas.getHeight() <= 0.0 ||
          canvas.getWidth() * canvas.getHeight() < 0.01)
        canvas = m_vectUnion;
      if (canvas.getWidth() > 0.0 && canvas.getHeight() > 0.0 &&
          !m_ps.m_pageObjectBoxes.empty())
      {
        const double canvasArea = canvas.getWidth() * canvas.getHeight();
        double bestScore = 0.0;
        double bestAreaDiff = 1e30;
        unsigned bestPage = 0;
        CDRBox bestFrame;
        bool found = false;
        for (const auto &pageIter : m_ps.m_pageObjectBoxes)
        {
          const unsigned pageIdx = pageIter.first;
          if (pageIdx >= m_ps.m_pages.size())
            continue;
          const CDRPage &pg = m_ps.m_pages[pageIdx];
          const double pageArea = pg.width * pg.height;
          for (const auto &box : pageIter.second)
          {
            const double bw = box.getWidth(), bh = box.getHeight();
            const double boxArea = bw * bh;
            if (bw <= 0.0 || bh <= 0.0)
              continue;
            if (pageArea > 0.0 && boxArea > 0.6 * pageArea)
              continue; // 页面底板不是容器
            if (boxArea < 0.2 * canvasArea)
              continue; // 内容里的小图元不是容器
            const double ox = std::min(canvas.getMinX() + canvas.getWidth(),
                                       box.getMinX() + bw) - std::max(canvas.getMinX(), box.getMinX());
            const double oy = std::min(canvas.getMinY() + canvas.getHeight(),
                                       box.getMinY() + bh) - std::max(canvas.getMinY(), box.getMinY());
            if (ox <= 0.0 || oy <= 0.0)
              continue;
            const double score = (ox * oy) / std::min(canvasArea, boxArea);
            const double areaDiff = fabs(log(boxArea / canvasArea));
            if (score > bestScore + 1e-9 ||
                (fabs(score - bestScore) <= 1e-9 && score > 0.0 && areaDiff < bestAreaDiff))
            {
              bestScore = score;
              bestAreaDiff = areaDiff;
              bestPage = pageIdx;
              bestFrame = box;
              found = true;
            }
          }
        }
        if (found && bestScore >= 0.95)
        {
          ClptDeferredUnit unit;
          unit.spnd = ++m_orphanDeferredId;
          unit.hasClip = false;
          unit.clipX = unit.clipY = unit.clipW = unit.clipH = 0.0;
          unit.hasXform = false;
          unit.scale = 1.0;
          unit.dx = unit.dy = 0.0;
          while (!m_fillOutputElementsStack.empty())
          {
            unit.lists.push_back(m_fillOutputElementsStack.top());
            m_fillOutputElementsStack.pop();
          }
          while (!m_fillOutputElementsQueue.empty())
          {
            unit.lists.push_back(m_fillOutputElementsQueue.front());
            m_fillOutputElementsQueue.pop();
          }
          const CDRPage &pg = m_ps.m_pages[bestPage];
          const double x1 = bestFrame.getMinX() - pg.offsetX;
          const double x2 = bestFrame.getMinX() + bestFrame.getWidth() - pg.offsetX;
          const double y1 = pg.height - (bestFrame.getMinY() + bestFrame.getHeight() - pg.offsetY);
          const double y2 = pg.height - (bestFrame.getMinY() - pg.offsetY);
          if (x2 > x1 && y2 > y1)
          {
            unit.hasClip = true;
            unit.clipX = x1;
            unit.clipY = y1;
            unit.clipW = x2 - x1;
            unit.clipH = y2 - y1;
          }
          m_clptDeferred[bestPage].push_back(std::move(unit));
          m_fillBigImage = 0;
          deferredOrphan = true;
        }
      }
      if (!deferredOrphan)
      {
        std::vector<CDROutputElementList> lists;
        while (!m_fillOutputElementsStack.empty())
        {
          lists.push_back(m_fillOutputElementsStack.top());
          m_fillOutputElementsStack.pop();
        }
        while (!m_fillOutputElementsQueue.empty())
        {
          lists.push_back(m_fillOutputElementsQueue.front());
          m_fillOutputElementsQueue.pop();
        }
        if (getenv("CDR_DEBUG_VECT"))
          fprintf(stderr, "[orphan] direct flush lists=%lu\n", (unsigned long)lists.size());
        for (auto &lst : lists)
          m_contentOutputElementsQueue.push(lst);
        m_fillBigImage = 0;
      }
    }
    else if (!getenv("CDR_ORPHAN_OFF") && !m_ps.m_clptDirect && !m_ps.m_clptDryRun &&
        (!m_fillOutputElementsStack.empty() || !m_fillOutputElementsQueue.empty()))
    {
      static unsigned sOrphanId = 0x40000000u;
      ClptDeferredUnit unit;
      unit.spnd = ++sOrphanId;
      unit.hasClip = false;
      unit.clipX = unit.clipY = unit.clipW = unit.clipH = 0.0;
      unit.hasXform = false;
      unit.scale = 1.0;
      unit.dx = unit.dy = 0.0;
      while (!m_fillOutputElementsStack.empty())
      {
        unit.lists.push_back(m_fillOutputElementsStack.top());
        m_fillOutputElementsStack.pop();
      }
      while (!m_fillOutputElementsQueue.empty())
      {
        unit.lists.push_back(m_fillOutputElementsQueue.front());
        m_fillOutputElementsQueue.pop();
      }
      unsigned pi = m_pageIndex ? m_pageIndex - 1 : 0;
      (void)pi;
      if (m_orphanFrameSet && !getenv("CDR_ORPHAN_FRAME_OFF"))
      {
        unit.hasFrame = true;
        unit.frameX = m_orphanFrame.getMinX();
        unit.frameY = m_orphanFrame.getMinY();
        unit.frameW = m_orphanFrame.getWidth();
        unit.frameH = m_orphanFrame.getHeight();
      }
      m_orphanUnits.push_back(std::move(unit));
    }
    m_currentVectLevel = 0;
    m_outputElementsStack = &m_contentOutputElementsStack;
    m_outputElementsQueue = &m_contentOutputElementsQueue;
    m_page = m_ps.m_pages[m_pageIndex ? m_pageIndex-1 : 0];
  }
  if (level <= m_currentPageLevel)
  {
    _endPage();
    m_currentPageLevel = 0;
  }
}

void libcdr::CDRContentCollector::collectFillStyleId(unsigned id)
{
  // fillId=0 表示这个对象没有自己的填充样式引用，不应该沿用上一个对象的样式
  // （否则整页对象都会被染成「最后一次设置的那个渐变」）。
  if (id == 0 && getenv("CDR_FILLID_RESET"))
  {
    m_currentFillStyle = libcdr::CDRFillStyle();
    m_currentFillStyleId = 0;
    return;
  }
  std::map<unsigned, CDRFillStyle>::const_iterator iter = m_ps.m_fillStyles.find(id);
  if (iter != m_ps.m_fillStyles.end())
    m_currentFillStyle = iter->second;
  m_currentFillStyleId = id;
  if (getenv("CDR_DEBUG_FILLID"))
    fprintf(stderr, "[style-id] id=%u found=%d fillType=%u stops=%zu\n", id,
            iter != m_ps.m_fillStyles.end() ? 1 : 0, (unsigned)m_currentFillStyle.fillType,
            m_currentFillStyle.gradient.m_stops.size());
}

void libcdr::CDRContentCollector::collectLineStyleId(unsigned id)
{
  std::map<unsigned, CDRLineStyle>::const_iterator iter = m_ps.m_lineStyles.find(id);
  if (iter != m_ps.m_lineStyles.end())
    m_currentLineStyle = iter->second;
}

void libcdr::CDRContentCollector::collectRotate(double angle, double cx, double cy)
{
  CDRTransform trafo1(1.0, 0.0, -cx, 0.0, 1.0, -cy);
  m_currentPath.transform(trafo1);
  CDRTransform trafo2(cos(angle), -sin(angle), 0, sin(angle), cos(angle), 0);
  m_currentPath.transform(trafo2);
  CDRTransform trafo3(1.0, 0.0, cx, 0.0, 1.0, cy);
  m_currentPath.transform(trafo3);
}

void libcdr::CDRContentCollector::collectPolygon()
{
  m_isInPolygon = true;
}

void libcdr::CDRContentCollector::collectSpline()
{
  m_isInSpline = true;
}

void libcdr::CDRContentCollector::collectPolygonTransform(unsigned numAngles, unsigned nextPoint, double rx, double ry, double cx, double cy)
{
  m_polygon.reset(new CDRPolygon(numAngles, nextPoint, rx, ry, cx, cy));
}

void libcdr::CDRContentCollector::_fillProperties(librevenge::RVNGPropertyList &propList)
{
  if (m_currentFillStyle.fillType == (unsigned short)-1 && m_currentStyleId)
  {
    CDRStyle tmpStyle;
    m_ps.getRecursedStyle(tmpStyle, m_currentStyleId);
    m_currentFillStyle = tmpStyle.m_fillStyle;
  }

  if (m_fillOpacity < 1.0)
    propList.insert("draw:opacity", m_fillOpacity, librevenge::RVNG_PERCENT);
  // 透明度只作用于紧接着的那一个填充：样式 blob 是按流顺序读到的，
  // 如果一直粘着不放（以前的做法），一个 0.69 的样式会顺着后面的图元
  // 一路洗下去，整张海报都被冲淡。Corel 是按样式 id 挂的，不是按顺序。
  const double trS = m_fillTrStart;
  const double trE = m_fillTrEnd;
  m_fillOpacity = 1.0;
  m_fillTrStart = 1.0;
  m_fillTrEnd = 1.0;
  // 透明度渐变（起止不同）单独给出来，渲染侧再做线性 alpha 渐变
  if (trS < 0.999 || trE < 0.999)
  {
    librevenge::RVNGString s;
    s.sprintf("%.4f", trS);
    propList.insert("cdr:tr-start", s);
    s.sprintf("%.4f", trE);
    propList.insert("cdr:tr-end", s);
  }
  if (m_currentFillStyle.fillType == 0)
    propList.insert("draw:fill", "none");
  else
  {
    if (m_currentFillStyle.fillType == (unsigned short)-1)
      propList.insert("draw:fill", "none");
    else
    {
      switch (m_currentFillStyle.fillType)
      {
      case 1: // Solid
        propList.insert("draw:fill", "solid");
        propList.insert("draw:fill-color", m_ps.getRGBColorString(m_currentFillStyle.color1));
        propList.insert("svg:fill-rule", "evenodd");
        break;
      case 2: // Gradient
        if (m_currentFillStyle.gradient.m_stops.empty())
          propList.insert("draw:fill", "none");
        else if (m_currentFillStyle.gradient.m_stops.size() == 1)
        {
          propList.insert("draw:fill", "solid");
          propList.insert("draw:fill-color", m_ps.getRGBColorString(m_currentFillStyle.gradient.m_stops[0].m_color));
          propList.insert("svg:fill-rule", "evenodd");
        }
        else if (m_currentFillStyle.gradient.m_stops.size() == 2)
        {
          double angle = m_currentFillStyle.gradient.m_angle * 180 / M_PI;
          normalizeAngle(angle);
          propList.insert("draw:fill", "gradient");
          propList.insert("draw:start-color", m_ps.getRGBColorString(m_currentFillStyle.gradient.m_stops[0].m_color));
          propList.insert("draw:end-color", m_ps.getRGBColorString(m_currentFillStyle.gradient.m_stops[1].m_color));
          propList.insert("draw:angle", (int)angle);
          if (getenv("CDR_DEBUG_FILLID"))
            fprintf(stderr, "[emit-grad] id=%u start=%s end=%s type=%u mode=%u\n",
                    m_currentFillStyleId, m_ps.getRGBColorString(m_currentFillStyle.gradient.m_stops[0].m_color).cstr(),
                    m_ps.getRGBColorString(m_currentFillStyle.gradient.m_stops[1].m_color).cstr(),
                    (unsigned)m_currentFillStyle.gradient.m_type, (unsigned)m_currentFillStyle.gradient.m_mode);
          switch (m_currentFillStyle.gradient.m_type)
          {
          case 1: // linear
          case 3: // conical
            propList.insert("draw:style", "linear");
            angle += 90.0;
            normalizeAngle(angle);
            propList.insert("draw:angle", (int)angle);
            propList.insert("draw:border", (double)(m_currentFillStyle.gradient.m_edgeOffset)/100.0, librevenge::RVNG_PERCENT);
            break;
          case 2: // radial
            propList.insert("draw:border", (2.0 * (double)(m_currentFillStyle.gradient.m_edgeOffset)/100.0), librevenge::RVNG_PERCENT);
            propList.insert("draw:style", "radial");
            propList.insert("svg:cx", (double)(0.5 + m_currentFillStyle.gradient.m_centerXOffset/200.0), librevenge::RVNG_PERCENT);
            propList.insert("svg:cy", (double)(0.5 + m_currentFillStyle.gradient.m_centerYOffset/200.0), librevenge::RVNG_PERCENT);
            // 原始偏移量（未做 /200 换算）另发一份：svg:cx/cy 的换算公式在 v1100
            // 里对不上真实中心点，但「偏移量是否为 0」足以区分「中心在对象内」
            // 与「中心远在对象外（整个对象落在渐变外圈 → 看上去是纯色）」。
            propList.insert("cdr:grad-cx", (double)(int)m_currentFillStyle.gradient.m_centerXOffset);
            propList.insert("cdr:grad-cy", (double)(int)m_currentFillStyle.gradient.m_centerYOffset);
            propList.insert("cdr:grad-edge", (double)(int)m_currentFillStyle.gradient.m_edgeOffset);
            break;
          case 4: // square
            propList.insert("draw:border", (2.0 * (double)(m_currentFillStyle.gradient.m_edgeOffset)/100.0), librevenge::RVNG_PERCENT);
            propList.insert("draw:style", "square");
            propList.insert("svg:cx", (double)(0.5 + m_currentFillStyle.gradient.m_centerXOffset/200.0), librevenge::RVNG_PERCENT);
            propList.insert("svg:cy", (double)(0.5 + m_currentFillStyle.gradient.m_centerYOffset/200.0), librevenge::RVNG_PERCENT);
            propList.insert("cdr:grad-cx", (double)(int)m_currentFillStyle.gradient.m_centerXOffset);
            propList.insert("cdr:grad-cy", (double)(int)m_currentFillStyle.gradient.m_centerYOffset);
            propList.insert("cdr:grad-edge", (double)(int)m_currentFillStyle.gradient.m_edgeOffset);
            break;
          default:
            propList.insert("draw:style", "linear");
            angle += 90.0;
            normalizeAngle(angle);
            propList.insert("draw:angle", (int)angle);
            librevenge::RVNGPropertyListVector vec;
            for (auto &gradStop : m_currentFillStyle.gradient.m_stops)
            {
              librevenge::RVNGPropertyList stopElement;
              stopElement.insert("svg:offset", gradStop.m_offset, librevenge::RVNG_PERCENT);
              stopElement.insert("svg:stop-color", m_ps.getRGBColorString(gradStop.m_color));
              stopElement.insert("svg:stop-opacity", m_fillOpacity, librevenge::RVNG_PERCENT);
              vec.append(stopElement);
            }
            propList.insert("svg:linearGradient", vec);
            break;
          }
        }
        else // output svg gradient as a hail mary pass towards ODG that does not really support it
        {
          propList.insert("draw:fill", "gradient");
          propList.insert("draw:style", "linear");
          double angle = m_currentFillStyle.gradient.m_angle * 180 / M_PI;
          angle += 90.0;
          normalizeAngle(angle);
          propList.insert("draw:angle", (int)angle);
          librevenge::RVNGPropertyListVector vec;
          for (auto &gradStop : m_currentFillStyle.gradient.m_stops)
          {
            librevenge::RVNGPropertyList stopElement;
            stopElement.insert("svg:offset", gradStop.m_offset, librevenge::RVNG_PERCENT);
            stopElement.insert("svg:stop-color", m_ps.getRGBColorString(gradStop.m_color));
            stopElement.insert("svg:stop-opacity", m_fillOpacity, librevenge::RVNG_PERCENT);
            vec.append(stopElement);
          }
          propList.insert("svg:linearGradient", vec);
        }
        break;
      case 7: // Pattern
      case 8: // Pattern
      {
        auto iterPattern = m_ps.m_patterns.find(m_currentFillStyle.imageFill.id);
        if (iterPattern != m_ps.m_patterns.end())
        {
          propList.insert("draw:fill", "bitmap");
          librevenge::RVNGBinaryData image;
          _generateBitmapFromPattern(image, iterPattern->second, m_currentFillStyle.color1, m_currentFillStyle.color2);
#if DUMP_PATTERN
          librevenge::RVNGString filename;
          filename.sprintf("pattern%.8x.bmp", m_currentFillStyle.imageFill.id);
          FILE *f = fopen(filename.cstr(), "wb");
          if (f)
          {
            const unsigned char *tmpBuffer = image.getDataBuffer();
            for (unsigned long k = 0; k < image.size(); k++)
              fprintf(f, "%c",tmpBuffer[k]);
            fclose(f);
          }
#endif
          propList.insert("draw:fill-image", image);
          propList.insert("librevenge:mime-type", "image/bmp");
          propList.insert("style:repeat", "repeat");
          if (m_currentFillStyle.imageFill.isRelative)
          {
            propList.insert("svg:width", m_currentFillStyle.imageFill.width, librevenge::RVNG_PERCENT);
            propList.insert("svg:height", m_currentFillStyle.imageFill.height, librevenge::RVNG_PERCENT);
          }
          else
          {
            double scaleX = 1.0;
            double scaleY = 1.0;
            if (m_currentFillStyle.imageFill.flags & 0x04) // scale fill with image
            {
              scaleX = m_currentTransforms.getScaleX();
              scaleY = m_currentTransforms.getScaleY();
            }
            propList.insert("svg:width", m_currentFillStyle.imageFill.width * scaleX);
            propList.insert("svg:height", m_currentFillStyle.imageFill.height * scaleY);
          }
          propList.insert("draw:fill-image-ref-point", "bottom-left");
          if (m_currentFillStyle.imageFill.isRelative)
          {
            if (!CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.xOffset) && !CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.xOffset))
              propList.insert("draw:fill-image-ref-point-x", m_currentFillStyle.imageFill.xOffset, librevenge::RVNG_PERCENT);
            if (!CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.yOffset) && !CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.yOffset))
              propList.insert("draw:fill-image-ref-point-y", m_currentFillStyle.imageFill.yOffset, librevenge::RVNG_PERCENT);
          }
          else
          {
            if (!CDR_ALMOST_ZERO(m_fillTransforms.getTranslateX()))
            {
              double xOffset = m_fillTransforms.getTranslateX() / m_currentFillStyle.imageFill.width;
              normalize(xOffset);
              propList.insert("draw:fill-image-ref-point-x", xOffset, librevenge::RVNG_PERCENT);
            }
            if (!CDR_ALMOST_ZERO(m_fillTransforms.getTranslateY()))
            {
              double yOffset = m_fillTransforms.getTranslateY() / m_currentFillStyle.imageFill.width;
              normalize(yOffset);
              propList.insert("draw:fill-image-ref-point-y", 1.0 - yOffset, librevenge::RVNG_PERCENT);
            }
          }
        }
        else
        {
          // We did not find the pattern, so fill solid with the background colour
          propList.insert("draw:fill", "solid");
          propList.insert("draw:fill-color", m_ps.getRGBColorString(m_currentFillStyle.color2));
          propList.insert("svg:fill-rule", "evenodd");
        }
      }
      break;
      case 9: // Bitmap
      case 11: // Texture
      {
        auto iterBmp = m_ps.m_bmps.find(m_currentFillStyle.imageFill.id);
        if (iterBmp != m_ps.m_bmps.end())
        {
          propList.insert("librevenge:mime-type", "image/bmp");
          propList.insert("draw:fill", "bitmap");
          propList.insert("draw:fill-image", iterBmp->second);
          propList.insert("style:repeat", "repeat");
          if (m_currentFillStyle.imageFill.isRelative)
          {
            propList.insert("svg:width", m_currentFillStyle.imageFill.width, librevenge::RVNG_PERCENT);
            propList.insert("svg:height", m_currentFillStyle.imageFill.height, librevenge::RVNG_PERCENT);
          }
          else
          {
            double scaleX = 1.0;
            double scaleY = 1.0;
            if (m_currentFillStyle.imageFill.flags & 0x04) // scale fill with image
            {
              scaleX = m_currentTransforms.getScaleX();
              scaleY = m_currentTransforms.getScaleY();
            }
            propList.insert("svg:width", m_currentFillStyle.imageFill.width * scaleX);
            propList.insert("svg:height", m_currentFillStyle.imageFill.height * scaleY);
          }
          propList.insert("draw:fill-image-ref-point", "bottom-left");
          if (m_currentFillStyle.imageFill.isRelative)
          {
            if (!CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.xOffset) && !CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.xOffset))
              propList.insert("draw:fill-image-ref-point-x", m_currentFillStyle.imageFill.xOffset, librevenge::RVNG_PERCENT);
            if (!CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.yOffset) && !CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.yOffset))
              propList.insert("draw:fill-image-ref-point-y", m_currentFillStyle.imageFill.yOffset, librevenge::RVNG_PERCENT);
          }
          else
          {
            if (!CDR_ALMOST_ZERO(m_fillTransforms.getTranslateX()))
            {
              double xOffset = m_fillTransforms.getTranslateX() / m_currentFillStyle.imageFill.width;
              while (xOffset < 0.0)
                xOffset += 1.0;
              while (xOffset > 1.0)
                xOffset -= 1.0;
              propList.insert("draw:fill-image-ref-point-x", xOffset, librevenge::RVNG_PERCENT);
            }
            if (!CDR_ALMOST_ZERO(m_fillTransforms.getTranslateY()))
            {
              double yOffset = m_fillTransforms.getTranslateY() / m_currentFillStyle.imageFill.width;
              while (yOffset < 0.0)
                yOffset += 1.0;
              while (yOffset > 1.0)
                yOffset -= 1.0;
              propList.insert("draw:fill-image-ref-point-y", 1.0 - yOffset, librevenge::RVNG_PERCENT);
            }
          }
        }
        else
          propList.insert("draw:fill", "none");
      }
      break;
      case 10: // Full color
      {
        auto iterVect = m_ps.m_vects.find(m_currentFillStyle.imageFill.id);
        if (iterVect != m_ps.m_vects.end())
          m_ps.m_usedVectIds.insert(m_currentFillStyle.imageFill.id);
        if (getenv("CDR_DEBUG_VECT"))
          fprintf(stderr, "[vect] fill10 lookup id=%u found=%d (have %lu)\n",
                  m_currentFillStyle.imageFill.id, (int)(iterVect != m_ps.m_vects.end()),
                  (unsigned long)m_ps.m_vects.size());
        if (iterVect != m_ps.m_vects.end())
        {
          propList.insert("draw:fill", "bitmap");
          propList.insert("librevenge:mime-type", "image/svg+xml");
          propList.insert("draw:fill-image", iterVect->second);
          propList.insert("style:repeat", "repeat");
          if (m_currentFillStyle.imageFill.isRelative)
          {
            propList.insert("svg:width", m_currentFillStyle.imageFill.width, librevenge::RVNG_PERCENT);
            propList.insert("svg:height", m_currentFillStyle.imageFill.height, librevenge::RVNG_PERCENT);
          }
          else
          {
            double scaleX = 1.0;
            double scaleY = 1.0;
            if (m_currentFillStyle.imageFill.flags & 0x04) // scale fill with image
            {
              scaleX = m_currentTransforms.getScaleX();
              scaleY = m_currentTransforms.getScaleY();
            }
            propList.insert("svg:width", m_currentFillStyle.imageFill.width * scaleX);
            propList.insert("svg:height", m_currentFillStyle.imageFill.height * scaleY);
          }
          propList.insert("draw:fill-image-ref-point", "bottom-left");
          if (m_currentFillStyle.imageFill.isRelative)
          {
            if (!CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.xOffset) && !CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.xOffset))
              propList.insert("draw:fill-image-ref-point-x", m_currentFillStyle.imageFill.xOffset, librevenge::RVNG_PERCENT);
            if (!CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.yOffset) && !CDR_ALMOST_ZERO(m_currentFillStyle.imageFill.yOffset))
              propList.insert("draw:fill-image-ref-point-y", m_currentFillStyle.imageFill.yOffset, librevenge::RVNG_PERCENT);
          }
          else
          {
            if (!CDR_ALMOST_ZERO(m_fillTransforms.getTranslateX()))
            {
              double xOffset = m_fillTransforms.getTranslateX() / m_currentFillStyle.imageFill.width;
              while (xOffset < 0.0)
                xOffset += 1.0;
              while (xOffset > 1.0)
                xOffset -= 1.0;
              propList.insert("draw:fill-image-ref-point-x", xOffset, librevenge::RVNG_PERCENT);
            }
            if (!CDR_ALMOST_ZERO(m_fillTransforms.getTranslateY()))
            {
              double yOffset = m_fillTransforms.getTranslateY() / m_currentFillStyle.imageFill.width;
              while (yOffset < 0.0)
                yOffset += 1.0;
              while (yOffset > 1.0)
                yOffset -= 1.0;
              propList.insert("draw:fill-image-ref-point-y", 1.0 - yOffset, librevenge::RVNG_PERCENT);
            }
          }
        }
        else
          propList.insert("draw:fill", "none");
      }
      break;
      default:
        propList.insert("draw:fill", "none");
        break;
      }
    }
  }
}

void libcdr::CDRContentCollector::_lineProperties(librevenge::RVNGPropertyList &propList)
{
  if (m_currentLineStyle.lineType == (unsigned short)-1 && m_currentStyleId)
  {
    CDRStyle tmpStyle;
    m_ps.getRecursedStyle(tmpStyle, m_currentStyleId);
    m_currentLineStyle = tmpStyle.m_lineStyle;
  }

  if (m_currentLineStyle.lineType == (unsigned short)-1)
    /* No line style specified and also no line style from the style id,
       the shape has no outline then. */
    propList.insert("draw:stroke", "none");
  else
  {
    if (m_currentLineStyle.lineType & 0x1)
      propList.insert("draw:stroke", "none");
    else if (m_currentLineStyle.lineType & 0x6)
    {
      if (m_currentLineStyle.dashArray.size() && (m_currentLineStyle.lineType & 0x4))
        propList.insert("draw:stroke", "dash");
      else
        propList.insert("draw:stroke", "solid");
      double scale = 1.0;
      if (m_currentLineStyle.lineType & 0x20) // scale line with image
      {
        scale = m_currentTransforms.getScaleX();
        double scaleY = m_currentTransforms.getScaleY();
        if (scaleY > scale)
          scale = scaleY;
      }
      scale *= m_currentLineStyle.stretch;
      propList.insert("svg:stroke-width", m_currentLineStyle.lineWidth * scale);
      propList.insert("svg:stroke-color", m_ps.getRGBColorString(m_currentLineStyle.color));

      switch (m_currentLineStyle.capsType)
      {
      case 1:
        propList.insert("svg:stroke-linecap", "round");
        break;
      case 2:
        propList.insert("svg:stroke-linecap", "square");
        break;
      default:
        propList.insert("svg:stroke-linecap", "butt");
      }

      switch (m_currentLineStyle.joinType)
      {
      case 1:
        propList.insert("svg:stroke-linejoin", "round");
        break;
      case 2:
        propList.insert("svg:stroke-linejoin", "bevel");
        break;
      default:
        propList.insert("svg:stroke-linejoin", "miter");
      }

      if (m_currentLineStyle.dashArray.size())
      {
        int dots1 = 0;
        int dots2 = 0;
        unsigned dots1len = 0;
        unsigned dots2len = 0;
        unsigned gap = 0;

        if (m_currentLineStyle.dashArray.size() >= 2)
        {
          dots1len = m_currentLineStyle.dashArray[0];
          gap = m_currentLineStyle.dashArray[1];
        }

        unsigned long count = m_currentLineStyle.dashArray.size() / 2;
        unsigned i = 0;
        for (; i < count;)
        {
          if (dots1len == m_currentLineStyle.dashArray[2*i])
            dots1++;
          else
            break;
          gap = gap < m_currentLineStyle.dashArray[2*i+1] ?  m_currentLineStyle.dashArray[2*i+1] : gap;
          i++;
        }
        if (i < count)
        {
          dots2len = m_currentLineStyle.dashArray[2*i];
          gap = gap < m_currentLineStyle.dashArray[2*i+1] ? m_currentLineStyle.dashArray[2*i+1] : gap;
        }
        for (; i < count;)
        {
          if (dots2len == m_currentLineStyle.dashArray[2*i])
            dots2++;
          else
            break;
          gap = gap < m_currentLineStyle.dashArray[2*i+1] ? m_currentLineStyle.dashArray[2*i+1] : gap;
          i++;
        }
        if (!dots2)
        {
          dots2 = dots1;
          dots2len = dots1len;
        }
        propList.insert("draw:dots1", dots1);
        propList.insert("draw:dots1-length", 72.0*(m_currentLineStyle.lineWidth * scale)*dots1len, librevenge::RVNG_POINT);
        propList.insert("draw:dots2", dots2);
        propList.insert("draw:dots2-length", 72.0*(m_currentLineStyle.lineWidth * scale)*dots2len, librevenge::RVNG_POINT);
        propList.insert("draw:distance", 72.0*(m_currentLineStyle.lineWidth * scale)*gap, librevenge::RVNG_POINT);
      }
    }
    else
    {
      propList.insert("draw:stroke", "solid");
      propList.insert("svg:stroke-width", 0.0);
      propList.insert("svg:stroke-color", "#000000");
    }
  }

  // Deal with line markers (arrows, etc.)
  if (!m_currentLineStyle.startMarker.empty())
  {
    CDRPath startMarker(m_currentLineStyle.startMarker);
    startMarker.transform(m_currentTransforms);
    if (!m_groupTransforms.empty())
      startMarker.transform(m_groupTransforms.top());
    CDRTransform tmpTrafo = CDRTransform(1.0, 0.0, 0.0, 0.0, -1.0, 0);
    startMarker.transform(tmpTrafo);
    librevenge::RVNGString path, viewBox;
    double width;
    startMarker.writeOut(path, viewBox, width);
    propList.insert("draw:marker-start-viewbox", viewBox);
    propList.insert("draw:marker-start-path", path);
    // propList.insert("draw:marker-start-width", width);
  }
  if (!m_currentLineStyle.endMarker.empty())
  {
    CDRPath endMarker(m_currentLineStyle.endMarker);
    endMarker.transform(m_currentTransforms);
    if (!m_groupTransforms.empty())
      endMarker.transform(m_groupTransforms.top());
    CDRTransform tmpTrafo = CDRTransform(-1.0, 0.0, 0.0, 0.0, -1.0, 0);
    endMarker.transform(tmpTrafo);
    librevenge::RVNGString path, viewBox;
    double width;
    endMarker.writeOut(path, viewBox, width);
    propList.insert("draw:marker-end-viewbox", viewBox);
    propList.insert("draw:marker-end-path", path);
    // propList.insert("draw:marker-end-width", width);
  }



}

void libcdr::CDRContentCollector::_generateBitmapFromPattern(librevenge::RVNGBinaryData &bitmap, const CDRPattern &pattern, const CDRColor &fgColor, const CDRColor &bgColor)
{
  unsigned height = pattern.height;
  unsigned width = pattern.width;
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

  // Create DIB file header
  writeU16(bitmap, 0x4D42);  // Type
  writeU32(bitmap, (int)tmpDIBFileSize); // Size
  writeU16(bitmap, 0); // Reserved1
  writeU16(bitmap, 0); // Reserved2
  writeU32(bitmap, (int)tmpDIBOffsetBits); // OffsetBits

  // Create DIB Info header
  writeU32(bitmap, 40); // Size

  writeU32(bitmap, (int)width);  // Width
  writeU32(bitmap, (int)height); // Height

  writeU16(bitmap, 1); // Planes
  writeU16(bitmap, 32); // BitCount
  writeU32(bitmap, 0); // Compression
  writeU32(bitmap, (int)tmpDIBImageSize); // SizeImage
  writeU32(bitmap, 0); // XPelsPerMeter
  writeU32(bitmap, 0); // YPelsPerMeter
  writeU32(bitmap, 0); // ColorsUsed
  writeU32(bitmap, 0); // ColorsImportant

  // The Bitmaps in CDR are padded to 32bit border
  unsigned lineWidth = (width + 7) / 8;

  unsigned foreground = m_ps._getRGBColor(fgColor);
  unsigned background = m_ps._getRGBColor(bgColor);

  for (unsigned j = height; j > 0; --j)
  {
    unsigned i = 0;
    unsigned k = 0;
    while (i <lineWidth && k < width)
    {
      unsigned l = 0;
      unsigned char c = 0;
      const unsigned index = (j-1)*lineWidth+i;
      if (index < pattern.pattern.size())
        c = pattern.pattern[index];
      i++;
      while (k < width && l < 8)
      {
        if (c & 0x80)
          writeU32(bitmap, (int)background);
        else
          writeU32(bitmap, (int)foreground);
        c <<= 1;
        l++;
        k++;
      }
    }
  }
}

void libcdr::CDRContentCollector::collectBitmap(unsigned imageId, double x1, double x2, double y1, double y2)
{
  auto iter = m_ps.m_bmps.find(imageId);
  if (getenv("CDR_DEBUG_BMP"))
    fprintf(stderr, "[bmp] placed id=%u found=%d level=%u pending=%lu rect=(%.2f,%.2f)-(%.2f,%.2f)\n",
            imageId, (int)(iter != m_ps.m_bmps.end()), (unsigned)m_currentObjectLevel,
            (unsigned long)m_currentImage.getImage().size(), x1, y1, x2, y2);
  if (iter != m_ps.m_bmps.end())
  {
    // v1100 的位图对象：记录里自带的 4 个坐标是「单位框」（实测恒为
    // (0.00,1.50)-(1.49,0.00)），真实落位在同一条记录给出的路径里。
    // 路径框存在且明显大于给定框（面积差 100 倍以上）时改用路径框。
    // CDR_BMP_RECT_OLD=1 可回退到旧行为。
    if (!getenv("CDR_BMP_RECT_OLD") && !m_currentPath.empty())
    {
      double px0 = 0.0, py0 = 0.0, px1 = 0.0, py1 = 0.0;
      const bool hasBox = m_currentPath.getBBox(px0, py0, px1, py1);
      if (getenv("CDR_DEBUG_BMP"))
        fprintf(stderr, "[bmp]   pathbbox has=%d (%.2f,%.2f)-(%.2f,%.2f)\n", (int)hasBox, px0, py0, px1, py1);
      if (hasBox)
      {
        const double pw = px1 - px0, ph = py1 - py0;
        const double gw = x2 > x1 ? x2 - x1 : x1 - x2;
        const double gh = y2 > y1 ? y2 - y1 : y1 - y2;
        if (pw > 0.0 && ph > 0.0 && (gw <= 0.0 || gh <= 0.0 || gw * gh < pw * ph * 0.01))
        {
          if (getenv("CDR_DEBUG_BMP"))
            fprintf(stderr, "[bmp]   rect from path (%.2f,%.2f)-(%.2f,%.2f) replaces (%.2f,%.2f)-(%.2f,%.2f)\n",
                    px0, py0, px1, py1, x1, y1, x2, y2);
          x1 = px0;
          x2 = px1;
          y1 = py0;
          y2 = py1;
        }
      }
    }
    m_currentImage = CDRImage(iter->second, x1, x2, y1, y2);
  }
}

void libcdr::CDRContentCollector::collectPpdt(const std::vector<std::pair<double, double> > &points, const std::vector<unsigned> &knotVector)
{
  m_splineData = CDRSplineData(points, knotVector);
}

void libcdr::CDRContentCollector::collectFillOpacity(double opacity)
{
  if (getenv("CDR_DEBUG_OPD"))
    fprintf(stderr, "[opd] depth=%zu op=%.3f\n", m_groupLevels.size(), opacity);
  // 组内对象上的「均匀透明度」是组透明度继承下来的副本：CorelDRAW 把整组当一层
  // 合成一次，而不是每个成员各减一次。蓝色海洋星 208 个花瓣都写着 50%/20%，
  // Corel 导出的 PDF 里却只有 104 个 /ca .5（其余 1305 个是 1.0）；逐对象套用会
  // 把整朵花洗成灰蓝（MAD 5.0 -> 11.5）。组级合成还没实现，组内先按不透明画。
  // 户型图(简) 那 6 个半透明地板都在组外（depth=0），照旧生效。
  if (!m_groupLevels.empty() && !m_currentVectLevel && !getenv("CDR_OP_GROUP"))
    opacity = 1.0;
  m_fillOpacity = opacity;
}

void libcdr::CDRContentCollector::collectFillTransparencyRange(double start, double end)
{
  m_fillTrStart = start;
  m_fillTrEnd = end;
}

void libcdr::CDRContentCollector::collectBBox(double x0, double y0, double x1, double y1)
{
  CDRBox bBox(x0, y0, x1, y1);
  // CDR_CLPT_LATE：clpt 内容自己的列表先出现，容器对象的页面级 bbox 后到。
  // 列表关掉后收到的第一个「容器 spnd 的」页面级 bbox 就是容器框。
  if (getenv("CDR_CLPT_LATE") && !m_currentVectLevel && m_clptLateVectSpnd &&
      m_lastPlainSpnd == m_clptLateContainerSpnd &&
      m_ps.m_clptFrame.find(m_clptLateVectSpnd) == m_ps.m_clptFrame.end() &&
      bBox.getWidth() > 0.0 && bBox.getHeight() > 0.0)
  {
    m_ps.m_clptFrame[m_clptLateVectSpnd] = bBox;
    if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[clpt] late frame id=%u owner=%u (%.1f,%.1f %.1fx%.1f)\n",
              m_clptLateVectSpnd, m_clptLateContainerSpnd, bBox.getMinX(), bBox.getMinY(),
              bBox.getWidth(), bBox.getHeight());
    m_clptLateVectSpnd = 0;
    m_clptLateContainerSpnd = 0;
  }
  // PowerClip 里的每个对象都带一个 bbox。老版文件里容器框拿不到，但内容对象
  // 自己的框有可能就是它在页面上的落位（Corel 会把内容按页面坐标存）。
  // 记第一份，供 CDR_CLPT_FRAME 实验用。
  if (getenv("CDR_CLPT_FRAME") && m_currentVectLevel && m_vectIsClpt && m_spnd &&
      m_ps.m_clptFrame.find(m_spnd) == m_ps.m_clptFrame.end() &&
      bBox.getWidth() > 0.0 && bBox.getHeight() > 0.0)
  {
    m_ps.m_clptFrame[m_spnd] = bBox;
    if (getenv("CDR_DEBUG_VECT"))
      fprintf(stderr, "[clpt] obj box spnd=%u (%.1f,%.1f %.1fx%.1f)\n", m_spnd, bBox.getMinX(),
              bBox.getMinY(), bBox.getWidth(), bBox.getHeight());
  }
  if (m_currentVectLevel)
  {
    if (m_ps.m_clptDirect)
    {
      // In direct mode m_page keeps the parameters of the real page, so the
      // canvas of the clpt is collected separately instead.
      if (!m_vectCanvasSet)
      {
        m_vectCanvasSet = true;
        m_vectCanvas = bBox;
      }
      if (getenv("CDR_DEBUG_BOX") && bBox.getWidth() * bBox.getHeight() > 200000.0)
        fprintf(stderr, "[vectg] spnd=%u box=(%.1f,%.1f %.1fx%.1f)\n", m_spnd, bBox.getMinX(),
                bBox.getMinY(), bBox.getWidth(), bBox.getHeight());
    }
    else if (CDR_ALMOST_ZERO(m_page.width) && CDR_ALMOST_ZERO(m_page.height))
    {
      m_page.width = bBox.getWidth();
      m_page.height = bBox.getHeight();
      m_page.offsetX = bBox.getMinX();
      m_page.offsetY = bBox.getMinY();
    }
  }
  else if (m_ps.m_clptDryRun)
  {
    // Dry run: remember the bounding boxes of the page objects; they are
    // used to assign each PowerClip canvas to its page.
    const unsigned pageKey = m_pageIndex ? m_pageIndex - 1 : 0;
    m_dryPageObjectBoxes[pageKey].push_back(bBox);
    // 同时按对象 spnd 索引：clpt 的容器对象就是它，直接把框取出来最准
    if (m_lastPlainSpnd)
      m_dryPageObjBySpnd[pageKey][m_lastPlainSpnd] = bBox;
  }
  m_currentBBox = bBox;
  // 累加当前 clpt 内容里所有图元的包围盒并集（内容自己的坐标空间）
  if (m_currentVectLevel && bBox.getWidth() > 0.0 && bBox.getHeight() > 0.0)
  {
    if (!m_vectUnionSet)
    {
      m_vectUnion = bBox;
      m_vectUnionSet = true;
      m_vectFirstBox = bBox;
    }
    else
    {
      const double ux0 = std::min(m_vectUnion.getMinX(), bBox.getMinX());
      const double uy0 = std::min(m_vectUnion.getMinY(), bBox.getMinY());
      const double ux1 = std::max(m_vectUnion.getMinX() + m_vectUnion.getWidth(),
                                  bBox.getMinX() + bBox.getWidth());
      const double uy1 = std::max(m_vectUnion.getMinY() + m_vectUnion.getHeight(),
                                  bBox.getMinY() + bBox.getHeight());
      m_vectUnion = CDRBox(ux0, uy0, ux1, uy1);
    }
  }
  // 等 153 段 clpt 内容依次出现时，容器框早已可用，按 spnd 直接取。
  if (m_currentObjSpnd && bBox.getWidth() > 0.0 && bBox.getHeight() > 0.0)
    m_plainBoxBySpnd[m_currentObjSpnd] = bBox;
  if (!m_currentVectLevel)
  {
    m_lastPlainBBox = bBox;
    m_lastPlainBBoxSet = true;
    if (m_lastPlainSpnd)
      m_plainBoxBySpnd[m_lastPlainSpnd] = bBox;
  }
}

void libcdr::CDRContentCollector::collectSpnd(unsigned spnd)
{
  if (getenv("CDR_DEBUG_VECT"))
    fprintf(stderr, "[vect] spnd=%u vectLevel=%u obj=%u grp=%zu page=%u\n", spnd,
            m_currentVectLevel, m_currentObjectLevel, m_groupLevels.size(),
            m_currentPageLevel);
  m_currentObjSpnd = spnd;
  if (!m_currentVectLevel)
    m_lastPlainSpnd = spnd; // 页面对象，clpt 内容的容器就在这类对象里
  if (m_currentVectLevel && !m_spnd)
  {
    m_spnd = spnd;
    if (m_clptLateContainerSpnd)
      m_clptLateVectSpnd = spnd;
    // v1100：页面对象的 bbox 全部排在 vect 列表之前，PowerClip 内容列表的
    // spnd 与它的容器对象相同，按 spnd 直接把容器框取回来。
    if (getenv("CDR_CLPT_LATE") && m_vectIsClpt &&
        m_ps.m_clptFrame.find(spnd) == m_ps.m_clptFrame.end())
    {
      auto pb = m_plainBoxBySpnd.find(spnd);
      if (pb != m_plainBoxBySpnd.end() && pb->second.getWidth() > 0.0 &&
          pb->second.getHeight() > 0.0)
      {
        m_ps.m_clptFrame[spnd] = pb->second;
        if (getenv("CDR_DEBUG_VECT"))
          fprintf(stderr, "[clpt] frame by spnd id=%u (%.3f,%.3f %.3fx%.3f)\n", spnd,
                  pb->second.getMinX(), pb->second.getMinY(), pb->second.getWidth(),
                  pb->second.getHeight());
      }
      else if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr, "[clpt] frame MISS id=%u plain=%lu\n", spnd,
                (unsigned long)m_plainBoxBySpnd.size());
    }
    if (m_ps.m_clptDryRun)
    {
      // 记下容器对象的框（页面坐标），用来认领页面/裁剪区
      m_dryClptFrames[spnd] = m_currentBBox;
      m_dryClptOwnerSpnd[spnd] = m_lastPlainSpnd;
      if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr, "[clpt] owner id=%u box=(%.3f,%.3f)-(%.3f,%.3f)\n", spnd,
                m_currentBBox.getMinX(), m_currentBBox.getMinY(),
                m_currentBBox.getMinX() + m_currentBBox.getWidth(),
                m_currentBBox.getMinY() + m_currentBBox.getHeight());
    }
    if (m_ps.m_clptDirect && !m_ps.m_clptDryRun)
    {
      // Switch to the coordinate system of the page this PowerClip was
      // assigned to, so its content is emitted with the right transform.
      auto iter = m_ps.m_clptPage.find(spnd);
      if (iter != m_ps.m_clptPage.end() && iter->second < m_ps.m_pages.size())
      {
        m_clptAssignedPage = iter->second;
        m_page = m_ps.m_pages[iter->second];
        // The container object this clpt was matched to defines the visible
        // area; convert it to the output coordinates of the page.
        auto frameIter = m_ps.m_clptFrame.find(spnd);
        if (frameIter != m_ps.m_clptFrame.end() &&
            !m_ps.m_clptGuessFrames.count(spnd))
        {
          const CDRBox &box = frameIter->second;
          const double x1 = box.getMinX() - m_page.offsetX;
          const double x2 = box.getMinX() + box.getWidth() - m_page.offsetX;
          const double y1 = m_page.height - (box.getMinY() + box.getHeight() - m_page.offsetY);
          const double y2 = m_page.height - (box.getMinY() - m_page.offsetY);
          m_clptHasClip = (x2 > x1 && y2 > y1);
          m_clptClipX = x1;
          m_clptClipY = y1;
          m_clptClipW = x2 - x1;
          m_clptClipH = y2 - y1;
          // 内容画布和容器框不在同一坐标尺度时，补一个缩放/平移把内容铺进框：
          // 取 cover（两边都盖满），左上角对齐，多出来的部分由裁剪框切掉。
          auto canvasIter2 = m_ps.m_clptCanvasBox.find(spnd);
          if (canvasIter2 != m_ps.m_clptCanvasBox.end() &&
              canvasIter2->second.getWidth() > 0.0 && canvasIter2->second.getHeight() > 0.0)
          {
            const CDRBox &cv = canvasIter2->second;
            const double cvMaxX = cv.getMinX() + cv.getWidth();
            const double cvMaxY = cv.getMinY() + cv.getHeight();
            double sx = (x2 - x1) / cv.getWidth();
            double sy = (y2 - y1) / cv.getHeight();
            double s = std::max(sx, sy);
            if (s > 0.0)
            {
              m_clptHasXform = true;
              m_clptScale = s;
              m_clptDx = x1 - cv.getMinX() * s;
              // 内容 y 轴与页面相反，最大值对齐框的上边
              m_clptDy = y1 - cvMaxY * s;
              if (getenv("CDR_DEBUG_VECT"))
                fprintf(stderr,
                        "[clpt] xform spnd=%u scale=%.4f dx=%.3f dy=%.3f "
                        "canvas=(%.2f,%.2f)-(%.2f,%.2f) frame=(%.2f,%.2f)-(%.2f,%.2f)\n",
                        spnd, s, m_clptDx, m_clptDy, cv.getMinX(), cv.getMinY(), cvMaxX, cvMaxY,
                        x1, y1, x2, y2);
            }
          }
        }
      }
    }
  }
  else if (!m_currentVectLevel)
    m_spnd = spnd;
}

void libcdr::CDRContentCollector::collectVectorPattern(unsigned id, const librevenge::RVNGBinaryData &data)
{
  librevenge::RVNGInputStream *input = data.getDataStream();
  if (!input)
    return;

  input->seek(0, librevenge::RVNG_SEEK_SET);
  bool supported = libcdr::CMXDocument::isSupported(input);
  if (getenv("CDR_DEBUG_VECT"))
    fprintf(stderr, "[vect] cmx id=%u bytes=%lu supported=%d\n", id,
            (unsigned long)data.size(), (int)supported);
  if (!supported)
    return;
  input->seek(0, librevenge::RVNG_SEEK_SET);
  librevenge::RVNGStringVector svgOutput;
  librevenge::RVNGSVGDrawingGenerator generator(svgOutput, "");
  bool ok = libcdr::CMXDocument::parse(input, &generator);
  if (getenv("CDR_DEBUG_VECT"))
    fprintf(stderr, "[vect] cmx parse id=%u ok=%d pages=%lu\n", id, (int)ok,
            (unsigned long)svgOutput.size());
  if (!ok)
    return;
  if (!svgOutput.empty())
  {
    const char *header =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"no\"?>\n<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\" \"http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd\">\n";
    librevenge::RVNGBinaryData output((const unsigned char *)header, strlen(header));
    output.append((const unsigned char *)svgOutput[0].cstr(), strlen(svgOutput[0].cstr()));
    m_ps.m_vects[id] = output;
  }
#if DUMP_VECT
  librevenge::RVNGString filename;
  filename.sprintf("vect%.8x.cmx", id);
  FILE *f = fopen(filename.cstr(), "wb");
  if (f)
  {
    const unsigned char *tmpBuffer = data.getDataBuffer();
    for (unsigned long k = 0; k < data.size(); k++)
      fprintf(f, "%c",tmpBuffer[k]);
    fclose(f);
  }
  filename.sprintf("vect%.8x.svg", id);
  f = fopen(filename.cstr(), "wb");
  if (f)
  {
    const unsigned char *tmpBuffer = m_ps.m_vects[id].getDataBuffer();
    for (unsigned long k = 0; k < m_ps.m_vects[id].size(); k++)
      fprintf(f, "%c",tmpBuffer[k]);
    fclose(f);
  }
#endif
}

void libcdr::CDRContentCollector::collectArtisticText(double x, double y)
{
  m_currentTextBox = CDRBox(x, y, x, y);
  // 美术字（单行文字）的宽度曾经被乘 2 —— 那是早期为了不让文字被裁而加的
  // 经验补偿，结果文本框宽度正好是 CorelDRAW 的两倍（实测：“产品齐全”
  // 本程序 521.7 单位 vs Corel 260.9）。默认按文件里的真实宽度走，
  // 需要旧行为时置 CDR_ARTTEXT_KEEP2=1。
  if (getenv("CDR_ARTTEXT_KEEP2"))
    m_currentBBox.m_w *= 2.0;
  std::map<unsigned, std::vector<CDRTextLine> >::const_iterator iter = m_ps.m_texts.find(m_spnd);
  if (iter != m_ps.m_texts.end())
    m_currentText = &(iter->second);
}

void libcdr::CDRContentCollector::collectParagraphText(double x, double y, double width, double height)
{
  m_currentTextBox.m_x = x;
  m_currentTextBox.m_y = y;
  m_currentTextBox.m_w = width;
  m_currentTextBox.m_h = height;
  std::map<unsigned, std::vector<CDRTextLine> >::const_iterator iter = m_ps.m_texts.find(m_spnd);
  if (iter != m_ps.m_texts.end())
    m_currentText = &(iter->second);
}

void libcdr::CDRContentCollector::collectStyleId(unsigned styleId)
{
  m_currentStyleId = styleId;
}

/* vim:set shiftwidth=2 softtabstop=2 expandtab: */




