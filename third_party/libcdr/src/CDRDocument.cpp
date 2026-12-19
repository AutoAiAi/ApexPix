/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/*
 * This file is part of the libcdr project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#include <algorithm>
#include <map>
#include <memory>
#include <string>

#include <libcdr/libcdr.h>
#include "CDRParser.h"
#include "CDRContentCollector.h"
#include "CDRStylesCollector.h"
#include "libcdr_utils.h"
#include "CDRDocumentStructure.h"

using namespace libcdr;

static std::vector<unsigned char> g_lastBitmapsData;
void libcdr::CDRDocument::takeLastBitmapsData(std::vector<unsigned char> &out)
{
  out.swap(g_lastBitmapsData);
}

namespace
{

static unsigned getCDRVersion(librevenge::RVNGInputStream *input)
{
  unsigned riff = readU32(input);
  if ((riff & 0xffff) == 0x4c57) // "WL<micro>\0"
    return 200;
  if (riff != CDR_FOURCC_RIFF)
    return 0;
  input->seek(4, librevenge::RVNG_SEEK_CUR);
  auto signature_c = (char)readU8(input);
  if (signature_c != 'C' && signature_c != 'c')
    return 0;
  auto signature_d = (char)readU8(input);
  if (signature_d != 'D' && signature_d != 'd')
    return 0;
  auto signature_r = (char)readU8(input);
  if (signature_r != 'R' && signature_r != 'r')
    return 0;
  unsigned char c = readU8(input);
  if (c == 0x20)
    return 300;
  else if (c < 0x31)
    return 0;
  else if (c < 0x3a)
    return 100 * (c - 0x30);
  else if (c < 0x41)
    return 0;
  return 100 * (c - 0x37);
}

/// Absolute overlap area of two boxes.
static double clptOverlapArea(const CDRBox &a, const CDRBox &b)
{
  const double x1 = std::max(a.getMinX(), b.getMinX());
  const double y1 = std::max(a.getMinY(), b.getMinY());
  const double x2 = std::min(a.getMinX() + a.getWidth(), b.getMinX() + b.getWidth());
  const double y2 = std::min(a.getMinY() + a.getHeight(), b.getMinY() + b.getHeight());
  if (x2 <= x1 || y2 <= y1)
    return 0.0;
  return (x2 - x1) * (y2 - y1);
}

/// Score how well a page object box works as the PowerClip container of the
/// given content canvas. The content of a PowerClip is clipped to the
/// container, so the container is (approximately) the part of the canvas
/// that stays visible: score by the overlap relative to the smaller of the
/// two areas. A box the size of the canvas scores 1.0, a much larger frame
/// only scores the covered fraction, and small objects inside the content
/// are filtered out upfront.
static double clptContainerScore(const CDRBox &canvas, const CDRBox &box)
{
  const double canvasArea = canvas.getWidth() * canvas.getHeight();
  const double boxArea = box.getWidth() * box.getHeight();
  if (canvasArea <= 0.0 || boxArea <= 0.0)
    return 0.0;
  if (boxArea < 0.2 * canvasArea)
    return 0.0; // a small object inside the content is not a container
  return clptOverlapArea(canvas, box) / std::min(canvasArea, boxArea);
}

/// Assign each PowerClip canvas to the page that contains the object which
/// most overlaps it (relative to the canvas area). Objects covering most of
/// the page (backgrounds) are ignored, and ties are broken towards keeping
/// the page order monotonic, which is how PowerClips are laid out in
/// practice. The bounding box of the matched container object is stored as
/// well; it defines the visible (clipped) area of the content.
static void computeClptPageAssignment(CDRParserState &ps,
                                      const std::map<unsigned, CDRBox> &canvases,
                                      const std::map<unsigned, CDRBox> &owners,
                                      const std::map<unsigned, std::vector<CDRBox> > &pageObjectBoxes,
                                      const std::map<unsigned, unsigned> &ownerSpnds,
                                      const std::map<unsigned, std::map<unsigned, CDRBox> > &pageObjBySpnd)
{
  unsigned lastPage = 0;
  for (const auto &canvasIter : canvases)
  {
    const CDRBox &canvas = canvasIter.second;
    // 最可靠的一条：clpt 的容器对象 spnd 已经记下来了，它在某页的框就是
    // 裁剪区（Corel 里图片正好裁在这个框内）。有就直接用，不做几何猜。
    auto osIter = ownerSpnds.find(canvasIter.first);
    if (osIter != ownerSpnds.end() && osIter->second)
    {
      int hitPage = -1;
      CDRBox hitBox;
      double hitAspect = 1e9;
      const double canvasAspect0 =
          canvas.getHeight() > 0.0 ? canvas.getWidth() / canvas.getHeight() : 0.0;
      for (const auto &spIter : pageObjBySpnd)
      {
        auto boxIter = spIter.second.find(osIter->second);
        if (boxIter == spIter.second.end())
          continue;
        const CDRBox &box = boxIter->second;
        if (box.getWidth() <= 0.0 || box.getHeight() <= 0.0)
          continue;
        if (spIter.first >= ps.m_pages.size())
          continue;
        const CDRPage &page3 = ps.m_pages[spIter.first];
        const double pageArea3 = page3.width * page3.height;
        if (pageArea3 > 0.0 && box.getWidth() * box.getHeight() > 0.6 * pageArea3)
          continue; // 页面底板，不是容器
        const double aspect3 = box.getWidth() / box.getHeight();
        const double d3 = canvasAspect0 > 0.0 ? fabs(log(aspect3 / canvasAspect0)) : 0.0;
        if (hitPage < 0 || d3 < hitAspect)
        {
          hitPage = (int)spIter.first;
          hitBox = box;
          hitAspect = d3;
        }
      }
      if (hitPage >= 0)
      {
        ps.m_clptPage[canvasIter.first] = (unsigned)hitPage;
        ps.m_clptFrame[canvasIter.first] = hitBox;
        lastPage = (unsigned)hitPage;
        if (getenv("CDR_DEBUG_VECT"))
          fprintf(stderr,
                  "[clpt] owner-spnd spnd=%u owner=%u page=%u frame=(%.3f,%.3f)-(%.3f,%.3f)\n",
                  canvasIter.first, osIter->second, (unsigned)hitPage, hitBox.getMinX(),
                  hitBox.getMinY(), hitBox.getMinX() + hitBox.getWidth(),
                  hitBox.getMinY() + hitBox.getHeight());
        continue;
      }
    }
    // 内容画布和页面对象常常不在同一个坐标系（有的文件 clpt 内容是一套
    // 小数值），先按画布试；对不上再用容器对象框（页面坐标）认领。
    auto ownerIter = owners.find(canvasIter.first);
    // 容器对象框只有在“和画布差不多大”时才是真的容器；比画布大 1.5 倍以上
    // 的多半是上一段内容/外层群组的框，拿它当探针和裁剪框会把内容张到别处。
    const bool ownerUsable =
        ownerIter != owners.end() && ownerIter->second.getWidth() > 0.0 &&
        ownerIter->second.getHeight() > 0.0 &&
        (canvas.getWidth() * canvas.getHeight() <= 0.0 ||
         ownerIter->second.getWidth() * ownerIter->second.getHeight() <=
             1.5 * canvas.getWidth() * canvas.getHeight());
    const CDRBox probe = ownerUsable ? ownerIter->second : canvas;
    double bestScore = 0.0;
    std::vector<unsigned> bestPages;
    for (const auto &pageIter : pageObjectBoxes)
    {
      const unsigned pageIdx = pageIter.first;
      if (pageIdx >= ps.m_pages.size())
        continue;
      const CDRPage &page = ps.m_pages[pageIdx];
      const double pageArea = page.width * page.height;
      for (const auto &box : pageIter.second)
      {
        if (pageArea > 0.0 && box.getWidth() * box.getHeight() > 0.6 * pageArea)
          continue; // page background
        const double score = clptContainerScore(probe, box);
        if (score < 0.3)
          continue;
        if (score > bestScore * (1.0 + 1e-9))
        {
          bestScore = score;
          bestPages.clear();
          bestPages.push_back(pageIdx);
        }
        else if (score >= bestScore * (1.0 - 1e-9))
          bestPages.push_back(pageIdx);
      }
    }
    if (bestPages.empty())
    {
      // 画布和页面对象不在同一坐标系时（内容自成一套小坐标），几何完全对
      // 不上。这时按“宽高比最接近”挑一个页面里的矩形框当容器：先把内容
      // 缩放铺进去、按框裁剪，出来的位置/比例和 Corel 里基本一致。
      if (!getenv("CDR_CLPT_NOGUESS"))
      {
        double bestAspect = 1e9;
        unsigned bestPage = 0;
        CDRBox bestBox;
        bool haveBest = false;
        const double cw = canvas.getWidth();
        const double ch = canvas.getHeight();
        const double canvasAspect = (cw > 0.0 && ch > 0.0) ? cw / ch : 0.0;
        for (const auto &pageIter2 : pageObjectBoxes)
        {
          const unsigned pageIdx = pageIter2.first;
          if (pageIdx >= ps.m_pages.size() || canvasAspect <= 0.0)
            continue;
          const CDRPage &page2 = ps.m_pages[pageIdx];
          const double pageArea2 = page2.width * page2.height;
          // 这一页已经放过内容框时，新框应该和它有相同的“套系”尺寸：同一个
          // 模板里的照片位是一批同样大的框。差太多的框多半属于别的页——
          // 版式相同的两页在几何上完全对称，光看宽高比是分不开的。
          double usedArea = 0.0;
          for (const auto &pIter : ps.m_clptPage)
          {
            if (pIter.second != pageIdx)
              continue;
            auto fIter = ps.m_clptFrame.find(pIter.first);
            if (fIter != ps.m_clptFrame.end())
              usedArea = std::max(usedArea, fIter->second.getWidth() * fIter->second.getHeight());
          }
          for (const auto &box : pageIter2.second)
          {
            if (box.getWidth() <= 0.0 || box.getHeight() <= 0.0)
              continue;
            if (pageArea2 > 0.0 && box.getWidth() * box.getHeight() > 0.6 * pageArea2)
              continue; // 页面背景
            if (box.getWidth() * box.getHeight() < 0.02 * pageArea2)
              continue; // 太小的文字块/图标
            const double boxArea = box.getWidth() * box.getHeight();
            if (usedArea > 0.0 && (boxArea > usedArea * 3.0 || boxArea < usedArea * 0.3))
              continue; // 和本页已用的框不是同一套尺寸
            const double d = fabs(log((box.getWidth() / box.getHeight()) / canvasAspect));
            if (d < bestAspect)
            {
              bestAspect = d;
              bestBox = box;
              bestPage = pageIdx;
              haveBest = true;
            }
          }
        }
        if (haveBest)
        {
          // 猜出来的框只用来“允许这段内容被画出来”和统计已用尺寸，不拿去
          // 裁剪/缩放：画布坐标和页面对象不在同一空间，拿猜的框去裁只会
          // 裁空。真正的落地交给渲染侧按图元实际包围盒处理。
          ps.m_clptPage[canvasIter.first] = bestPage;
          ps.m_clptFrame[canvasIter.first] = bestBox;
          ps.m_clptGuessFrames.insert(canvasIter.first);
          lastPage = bestPage;
          if (getenv("CDR_DEBUG_VECT"))
            fprintf(stderr,
                    "[clpt] guessed spnd=%u page=%u dAspect=%.2f frame=(%.1f,%.1f)-(%.1f,%.1f)\n",
                    canvasIter.first, bestPage, bestAspect, bestBox.getMinX(),
                    bestBox.getMinY(), bestBox.getMinX() + bestBox.getWidth(),
                    bestBox.getMinY() + bestBox.getHeight());
          continue;
        }
      }
      continue;
    }
    unsigned assigned = bestPages.front();
    for (unsigned candidate : bestPages)
    {
      if (candidate >= lastPage)
      {
        assigned = candidate;
        break;
      }
    }
    ps.m_clptPage[canvasIter.first] = assigned;
    lastPage = assigned;
    // 容器框：优先用容器对象自己的框（页面坐标，最准），否则退回到
    // 页面对象里和内容画布最贴合的那个。
    if (ownerUsable)
    {
      ps.m_clptFrame[canvasIter.first] = ownerIter->second;
      if (getenv("CDR_DEBUG_VECT"))
        fprintf(stderr,
                "[clpt] matched(owner) spnd=%u page=%u frame=(%.3f,%.3f)-(%.3f,%.3f)\n",
                canvasIter.first, assigned, ownerIter->second.getMinX(),
                ownerIter->second.getMinY(),
                ownerIter->second.getMinX() + ownerIter->second.getWidth(),
                ownerIter->second.getMinY() + ownerIter->second.getHeight());
    }
    // On the chosen page, the container is the object with the best score.
    auto pageIter = pageObjectBoxes.find(assigned);
    if (pageIter != pageObjectBoxes.end() &&
        ps.m_clptFrame.find(canvasIter.first) == ps.m_clptFrame.end())
    {
      double frameScore = 0.0;
      CDRBox frameBox;
      const CDRPage &assignedPage = ps.m_pages[assigned];
      const double assignedPageArea = assignedPage.width * assignedPage.height;
      for (const auto &box : pageIter->second)
      {
        if (assignedPageArea > 0.0 && box.getWidth() * box.getHeight() > 0.6 * assignedPageArea)
          continue; // page background
        const double score = clptContainerScore(probe, box);
        if (score > frameScore)
        {
          frameScore = score;
          frameBox = box;
        }
      }
      if (frameScore >= 0.3)
      {
        ps.m_clptFrame[canvasIter.first] = frameBox;
        if (getenv("CDR_DEBUG_VECT"))
          fprintf(stderr,
                  "[clpt] matched spnd=%u page=%u score=%.2f canvas=(%.3f,%.3f)-(%.3f,%.3f) "
                  "frame=(%.3f,%.3f)-(%.3f,%.3f)\n",
                  canvasIter.first, assigned, frameScore,
                  canvas.getMinX(), canvas.getMinY(),
                  canvas.getMinX() + canvas.getWidth(), canvas.getMinY() + canvas.getHeight(),
                  frameBox.getMinX(), frameBox.getMinY(),
                  frameBox.getMinX() + frameBox.getWidth(), frameBox.getMinY() + frameBox.getHeight());
      }
    }
  }
}

} // anonymous namespace

/**
Analyzes the content of an input stream to see if it can be parsed
\param input_ The input stream
\return A value that indicates whether the content from the input
stream is a Corel Draw Document that libcdr is able to parse
*/
CDRAPI bool libcdr::CDRDocument::isSupported(librevenge::RVNGInputStream *input_) try
{
  if (!input_)
    return false;

  librevenge::RVNGInputStream *tmpInput = input_;
  std::shared_ptr<librevenge::RVNGInputStream> input(input_, CDRDummyDeleter());

  input->seek(0, librevenge::RVNG_SEEK_SET);
  unsigned version = getCDRVersion(input.get());
  if (version)
    return true;
  if (tmpInput->isStructured())
  {
    input.reset(tmpInput->getSubStreamByName("content/riffData.cdr"));
    if (!input)
      input.reset(tmpInput->getSubStreamByName("content/root.dat"));
  }
  tmpInput->seek(0, librevenge::RVNG_SEEK_SET);
  if (!input)
    return false;
  input->seek(0, librevenge::RVNG_SEEK_SET);
  version = getCDRVersion(input.get());
  if (!version)
    return false;
  return true;
}
catch (...)
{
  return false;
}

/**
Parses the input stream content. It will make callbacks to the functions provided by a
CDRPaintInterface class implementation when needed. This is often commonly called the
'main parsing routine'.
\param input_ The input stream
\param painter A CDRPainterInterface implementation
\return A value that indicates whether the parsing was successful
*/
CDRAPI bool libcdr::CDRDocument::parse(librevenge::RVNGInputStream *input_, librevenge::RVNGDrawingInterface *painter)
{
  if (!input_ || !painter)
    return false;

  std::shared_ptr<librevenge::RVNGInputStream> input(input_, CDRDummyDeleter());

  input->seek(0, librevenge::RVNG_SEEK_SET);
  bool retVal = false;
  unsigned version = 0;
  try
  {
    version = getCDRVersion(input.get());
    if (version)
    {
      input->seek(0, librevenge::RVNG_SEEK_SET);
      CDRParserState ps;
      std::vector<std::unique_ptr<librevenge::RVNGInputStream>> dummyDataStreams;
      CDRStylesCollector stylesCollector(ps);
      CDRParser stylesParser(dummyDataStreams, &stylesCollector);
      if (version >= 300)
        retVal = stylesParser.parseRecords(input.get());
      else
        retVal = stylesParser.parseWaldo(input.get());
      if (ps.m_pages.empty())
        retVal = false;
      if (retVal)
      {
        input->seek(0, librevenge::RVNG_SEEK_SET);
        CDRContentCollector contentCollector(ps, painter);
        CDRParser contentParser(dummyDataStreams, &contentCollector);
        if (version >= 300)
          retVal = contentParser.parseRecords(input.get());
        else
          retVal = contentParser.parseWaldo(input.get());
      }
      return retVal;
    }
  }
  catch (libcdr::EndOfStreamException const &)
  {
    // This can only happen if isSupported() has not been called before
    return false;
  }

  librevenge::RVNGInputStream *tmpInput = input_;
  try
  {
    std::vector<std::string> dataFiles;
    if (tmpInput->isStructured())
    {
      tmpInput->seek(0, librevenge::RVNG_SEEK_SET);
      input.reset(tmpInput->getSubStreamByName("content/riffData.cdr"));
      if (!input)
      {
        tmpInput->seek(0, librevenge::RVNG_SEEK_SET);
        input.reset(tmpInput->getSubStreamByName("content/root.dat"));
        if (input)
        {
          std::unique_ptr<librevenge::RVNGInputStream> tmpStream(tmpInput->getSubStreamByName("content/dataFileList.dat"));
          if (bool(tmpStream))
          {
            std::string dataFileName;
            while (!tmpStream->isEnd())
            {
              unsigned char character = readU8(tmpStream.get());
              if (character == 0x0a)
              {
                dataFiles.push_back(dataFileName);
                dataFileName.clear();
              }
              else
                dataFileName += (char)character;
            }
            if (!dataFileName.empty())
              dataFiles.push_back(dataFileName);
          }
        }
      }
    }
    std::vector<std::unique_ptr<librevenge::RVNGInputStream>> dataStreams;
    dataStreams.reserve(dataFiles.size());
    g_lastBitmapsData.clear();
    int bitmapsStreamIdx = -1;
    for (const auto &dataFile : dataFiles)
    {
      std::string streamName("content/data/");
      streamName += dataFile;
      CDR_DEBUG_MSG(("Extracting stream: %s\n", streamName.c_str()));
      tmpInput->seek(0, librevenge::RVNG_SEEK_SET);
      std::unique_ptr<librevenge::RVNGInputStream> strm(tmpInput->getSubStreamByName(streamName.c_str()));
      if (dataFile == "Bitmaps.dat" && strm)
        bitmapsStreamIdx = (int)dataStreams.size();
      dataStreams.push_back(std::move(strm));
    }
    if (!input)
      input.reset(tmpInput, CDRDummyDeleter());
    input->seek(0, librevenge::RVNG_SEEK_SET);
    const unsigned contentVersion = getCDRVersion(input.get());
    CDRParserState ps;
    {
      // libcdr extension to the getSubStreamByName. Will extract the first stream in the
      // given directory
      tmpInput->seek(0, librevenge::RVNG_SEEK_SET);
      std::unique_ptr<librevenge::RVNGInputStream> cmykProfile(tmpInput->getSubStreamByName("color/profiles/cmyk/"));
      if (cmykProfile)
        ps.setColorTransform(cmykProfile.get());
    }
    {
      tmpInput->seek(0, librevenge::RVNG_SEEK_SET);
      std::unique_ptr<librevenge::RVNGInputStream> rgbProfile(tmpInput->getSubStreamByName("color/profiles/rgb/"));
      if (rgbProfile)
        ps.setColorTransform(rgbProfile.get());
    }
    CDRStylesCollector stylesCollector(ps);
    CDRParser stylesParser(dataStreams, &stylesCollector);
    input->seek(0, librevenge::RVNG_SEEK_SET);
    retVal = stylesParser.parseRecords(input.get());
    if (ps.m_pages.empty())
      retVal = false;
    // 老版（裸 RIFF，无 content/ 目录）同样可能有 clpt 内容没人消费：北国风情画
    // 的 13 段底纹/照片就是这种。dry-run 通路本来只对 X6+ 开，这里对老版也开
    // （CDR_CLPT_OLD_OFF=1 可关）。
    if (retVal && (contentVersion >= 1600 || !getenv("CDR_CLPT_OLD_OFF")))
    {
      // CDR X6+ files can store PowerClip (clpt) content that is never
      // referenced by a fill style of type 10; libcdr would silently drop
      // it. Detect that case, run a dry content pass to collect the clpt
      // canvases and the page object boxes, assign each canvas to a page,
      // and let the real pass draw the content on top of that page (see
      // CDRContentCollector).
      bool hasVectFill = false;
      for (const auto &fillIter : ps.m_fillStyles)
      {
        if (fillIter.second.fillType == 10)
        {
          hasVectFill = true;
          break;
        }
      }
      if (!hasVectFill || 1) // 即使有矢量填充，也可能压根没有图元用到它
                              // （刘萍展架的 6 张照片就是这种情况），
                              // 直绘通路照样开；真用到的会按 spnd 跳过
      {
        ps.m_clptDirect = true;
        ps.m_clptDryRun = true;
        try
        {
          input->seek(0, librevenge::RVNG_SEEK_SET);
          CDRContentCollector dryCollector(ps, nullptr);
          CDRParser dryParser(dataStreams, &dryCollector);
          dryParser.parseRecords(input.get());
          if (getenv("CDR_DEBUG_VECT"))
            fprintf(stderr, "[clpt] dry canvases=%lu frames=%lu ownerSpnds=%lu pageObjs=%lu\n",
                    (unsigned long)dryCollector.m_dryClptCanvases.size(),
                    (unsigned long)dryCollector.m_dryClptFrames.size(),
                    (unsigned long)dryCollector.m_dryClptOwnerSpnd.size(),
                    (unsigned long)dryCollector.m_dryPageObjBySpnd.size());
          ps.m_pageObjectBoxes = dryCollector.m_dryPageObjectBoxes;
          computeClptPageAssignment(ps, dryCollector.m_dryClptCanvases,
                                    dryCollector.m_dryClptFrames,
                                    dryCollector.m_dryPageObjectBoxes,
                                    dryCollector.m_dryClptOwnerSpnd,
                                    dryCollector.m_dryPageObjBySpnd);
          if (ps.m_clptPage.empty() && getenv("CDR_CLPT_FORCE"))
          {
            // 实验开关：对不上页面时也强行挂到第 1 页，看看 clpt 里到底有什么
            for (const auto &canvasIter : dryCollector.m_dryClptCanvases)
              ps.m_clptPage[canvasIter.first] = 0;
            fprintf(stderr, "[clpt] force-assigned %lu canvases to page 0\n",
                    (unsigned long)ps.m_clptPage.size());
          }
        }
        catch (...)
        {
          if (getenv("CDR_DEBUG_VECT"))
            fprintf(stderr, "[clpt] dry-run threw, canvases dropped\n");
          ps.m_clptPage.clear();
        }
        ps.m_clptDryRun = false;
        if (getenv("CDR_DEBUG_VECT"))
        {
          for (const auto &assignIter : ps.m_clptPage)
            fprintf(stderr, "[clpt] assigned spnd=%u -> page=%u\n",
                    assignIter.first, assignIter.second);
        }
        if (ps.m_clptPage.empty())
          ps.m_clptDirect = false; // nothing to recover, behave as before
      }
    }
    if (retVal)
    {
      input->seek(0, librevenge::RVNG_SEEK_SET);
      CDRContentCollector contentCollector(ps, painter);
      CDRParser contentParser(dataStreams, &contentCollector);
      retVal = contentParser.parseRecords(input.get());
    }
    if (bitmapsStreamIdx >= 0 && bitmapsStreamIdx < (int)dataStreams.size())
    {
      librevenge::RVNGStringStream *ss = dynamic_cast<librevenge::RVNGStringStream *>(dataStreams[(size_t)bitmapsStreamIdx].get());
      if (ss)
        ss->takeBuffer(g_lastBitmapsData);
    }
  }
  catch (libcdr::EndOfStreamException const &)
  {
    retVal = false;
  }
  return retVal;
}

/* vim:set shiftwidth=2 softtabstop=2 expandtab: */


