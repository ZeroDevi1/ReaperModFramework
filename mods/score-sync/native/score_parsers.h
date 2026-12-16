#pragma once

#include "score_model.h"

#include <string>

namespace rmf::score {

// 统一解析入口：自动按扩展名分发 .mscz / .mscx / .mxl / .musicxml / .xml
bool ParseScoreFile(const std::wstring& path, ScoreDocument& outDoc, std::string& outError);

// 直接解析 MuseScore XML (.mscx)
bool ParseMuseScoreXml(const std::string& xmlText,
                       const std::string& fallbackTitle,
                       const std::string& sourceFormat,
                       ScoreDocument& outDoc,
                       std::string& outError);

// 直接解析 MusicXML (score-partwise)
bool ParseMusicXml(const std::string& xmlText,
                   const std::string& fallbackTitle,
                   const std::string& sourceFormat,
                   ScoreDocument& outDoc,
                   std::string& outError);

// 基于音符自动推断和弦符号（当原谱不含 <Harmony>/<harmony> 时自动启用）
std::vector<ScoreChordSymbol> InferChordSymbols(const ScoreDocument& doc);

} // namespace rmf::score
