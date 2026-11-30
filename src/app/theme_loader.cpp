#include "app/theme_loader.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <utility>

#include "platform/file_io.h"
#include "app/json.h"
#include "app/color.h"
#include "app/log.h"

namespace fr {

namespace {

// v0.6.2 d364：多语言皮肤名（方案 D，KDE .desktop 模式）。
// 收集对象里所有 "name[后缀]" 键 → meta.localized_names（后缀统一小写：
// "name[en-US]" → "en-us"；"name[]"/无 ']' 的畸形键忽略；非字符串值忽略）。
void collect_localized_names(const json::Value& obj, SkinMeta* meta) {
  if (obj.type != json::Type::Object) return;
  for (const auto& kv : obj.object) {
    if (kv.first.rfind("name[", 0) != 0) continue;
    const size_t close = kv.first.find(']');
    if (close == std::string::npos || close < 6) continue;  // "name[]" 空后缀
    std::string suf = kv.first.substr(5, close - 5);
    for (auto& c : suf) c = (char)std::tolower((unsigned char)c);
    if (kv.second.type == json::Type::String) meta->localized_names[suf] = kv.second.string;
  }
}

// name 与全部 name[xx] 均无有效值 → 该皮肤跳过加载（用户拍板 d364）。
bool skin_name_missing(const SkinMeta& meta) {
  if (!meta.name.empty()) return false;
  for (const auto& kv : meta.localized_names)
    if (!kv.second.empty()) return false;
  return true;
}

// ============================ 取值 / 校验 ============================

bool parse_color_checked(const std::string& s, NVGcolor* out) {
  color::Rgba c;
  if (!color::parse(s, &c)) return false;
  *out = to_nvg_color(c);
  return true;
}

const json::Value* dig(const json::Value& root, std::initializer_list<const char*> path) {
  const json::Value* cur = &root;
  for (const char* k : path) {
    cur = cur->find(k);
    if (!cur) return nullptr;
  }
  return cur;
}

void num_field(const json::Value& root, std::initializer_list<const char*> path, float* dst,
               const char* ctx, std::vector<std::string>* warns) {
  if (const json::Value* v = dig(root, path)) {
    if (v->type == json::Type::Number) {
      *dst = static_cast<float>(v->number);
      return;
    }
    if (warns) warns->push_back(std::string(ctx) + ": 非数值，保留默认");
  }
}

void bool_from_shape(const json::Value& shape, const char* key, bool* dst, const char* ctx,
                     std::vector<std::string>* warns) {
  if (const json::Value* v = shape.find(key)) {
    if (v->type == json::Type::Bool) {
      *dst = v->boolean;
      return;
    }
    if (v->type == json::Type::String) {
      if (v->string == "circle") {
        *dst = true;
        return;
      }
      if (v->string == "square") {
        *dst = false;
        return;
      }
    }
    if (warns) warns->push_back(std::string(ctx) + "." + key + ": 非 circle/square，保留默认");
  }
}

// ===== 颜色表（名称 → 成员指针）=====
struct ColRef {
  const char* name;
  NVGcolor Theme::*p;
};
const ColRef kCols[] = {
    {"topBarBg", &Theme::topBarBg},
    {"barBg", &Theme::barBg},
    {"barBorderTopBar", &Theme::barBorderTopBar},
    {"barBorderBottomBar", &Theme::barBorderBottomBar},
    {"titleText", &Theme::titleText},
    {"subText", &Theme::subText},
    {"mutedText", &Theme::mutedText},
    {"badgeBg", &Theme::badgeBg},
    {"badgeText", &Theme::badgeText},
    {"icon", &Theme::icon},
    {"iconDim", &Theme::iconDim},
    {"iconDisabled", &Theme::iconDisabled},
    {"winIcon", &Theme::winIcon},
    {"winHoverBg", &Theme::winHoverBg},
    {"winPressBg", &Theme::winPressBg},
    {"winCloseHoverBg", &Theme::winCloseHoverBg},
    {"winClosePressBg", &Theme::winClosePressBg},
    {"winCloseHoverIcon", &Theme::winCloseHoverIcon},
    {"btnHoverBg", &Theme::btnHoverBg},
    {"btnPressBg", &Theme::btnPressBg},
    {"btnBg", &Theme::btnBg},  // d201 按钮常态底色
    {"btnFg", &Theme::btnFg},  // d201 按钮前景
    {"muteIcon", &Theme::muteIcon},
    {"muteTrack", &Theme::muteTrack},
    {"muteKnob", &Theme::muteKnob},
    {"track", &Theme::track},
    {"buffer", &Theme::buffer},
    {"played", &Theme::played},
    {"knob", &Theme::knob},
    {"knobHaloDrag", &Theme::knobHaloDrag},
    {"chapterTick", &Theme::chapterTick},
    {"playButtonBg", &Theme::playButtonBg},
    {"playButtonBorder", &Theme::playButtonBorder},
    {"playButtonIcon", &Theme::playButtonIcon},
    {"previewBg", &Theme::previewBg},
    {"previewBorder", &Theme::previewBorder},
    {"previewTimeBg", &Theme::previewTimeBg},
    {"previewTimeText", &Theme::previewTimeText},
    {"stageBg", &Theme::stageBg},
    {"stageBorder", &Theme::stageBorder},  // d193 视频区内嵌浮卡外描边
    {"stageText", &Theme::stageText},        // d220 舞台主文字色
    {"stageSubText", &Theme::stageSubText},  // d220 舞台次文字色
    {"winBorder", &Theme::winBorder},      // d198 窗口外框
    {"topBarBorder", &Theme::topBarBorder},  // d198 标题栏四边
    {"botBarBorder", &Theme::botBarBorder},  // d198 操作栏四边
};

void apply_colors(Theme* t, const json::Value& colors, const char* ctx,
                  std::vector<std::string>* warns) {
  if (colors.type != json::Type::Object) return;
  for (const auto& kv : colors.object) {
    const ColRef* ref = nullptr;
    for (const auto& c : kCols)
      if (kv.first == c.name) {
        ref = &c;
        break;
      }
    if (!ref) {
      if (warns) warns->push_back(std::string(ctx) + ": 未知颜色键 " + kv.first);
      continue;
    }
    if (kv.second.type != json::Type::String) {
      if (warns) warns->push_back(std::string(ctx) + "." + kv.first + ": 非字符串");
      continue;
    }
    NVGcolor col{};
    if (!parse_color_checked(kv.second.string, &col)) {
      if (warns) warns->push_back(std::string(ctx) + "." + kv.first + ": 颜色非法，保留默认");
      continue;
    }
    t->*(ref->p) = col;
  }
}

void apply_shape(Theme* t, const json::Value& shape, const char* ctx, std::vector<std::string>* warns) {
  if (shape.type != json::Type::Object) return;
  num_field(shape, {"windowRadius"}, &t->shape.windowRadius, ctx, warns);
  num_field(shape, {"progressRadius"}, &t->shape.progressRadius, ctx, warns);
  num_field(shape, {"knobSizeOverride"}, &t->shape.knobSizeOverride, ctx, warns);
  num_field(shape, {"playButtonSizeOverride"}, &t->shape.playButtonSizeOverride, ctx, warns);
  bool_from_shape(shape, "knobShape", &t->shape.knobCircle, ctx, warns);
  bool_from_shape(shape, "playButtonShape", &t->shape.playButtonCircle, ctx, warns);
  if (const json::Value* v = shape.find("playButtonTinted")) {
    if (v->type == json::Type::Bool)
      t->shape.playButtonTinted = v->boolean;
    else if (warns)
      warns->push_back(std::string(ctx) + ".playButtonTinted: 非布尔");
  }
}

void apply_layout(Theme* t, const json::Value& layout, const char* ctx,
                  std::vector<std::string>* warns) {
  if (layout.type != json::Type::Object) return;
  using L = Theme::Layout;
  L& l = t->layout;
  num_field(layout, {"topBar", "height"}, &l.topBarH, ctx, warns);
  num_field(layout, {"topBar", "paddingLeft"}, &l.topBarPadL, ctx, warns);
  num_field(layout, {"title", "fontSize"}, &l.titleFont, ctx, warns);
  num_field(layout, {"badge", "fontSize"}, &l.badgeFont, ctx, warns);
  num_field(layout, {"badge", "radius"}, &l.badgeRadius, ctx, warns);
  num_field(layout, {"badge", "paddingX"}, &l.badgePadX, ctx, warns);
  num_field(layout, {"badge", "paddingY"}, &l.badgePadY, ctx, warns);
  num_field(layout, {"badge", "marginLeft"}, &l.badgeMarginL, ctx, warns);
  num_field(layout, {"winButtons", "width"}, &l.winBtnW, ctx, warns);
  num_field(layout, {"winButtons", "height"}, &l.winBtnH, ctx, warns);
  num_field(layout, {"winButtons", "iconSize"}, &l.winIconSize, ctx, warns);
  num_field(layout, {"winButtons", "iconStroke"}, &l.winIconStroke, ctx, warns);
  num_field(layout, {"bottomBar", "height"}, &l.botBarH, ctx, warns);
  num_field(layout, {"bottomBar", "paddingX"}, &l.botBarPadX, ctx, warns);
  num_field(layout, {"bottomBar", "gap"}, &l.botBarGap, ctx, warns);
  num_field(layout, {"bottomBar", "button", "hitSize"}, &l.btnHit, ctx, warns);
  num_field(layout, {"bottomBar", "button", "boxSize"}, &l.btnBoxW, ctx, warns);
  num_field(layout, {"bottomBar", "button", "radius"}, &l.btnRadius, ctx, warns);
  num_field(layout, {"bottomBar", "button", "pitch"}, &l.btnPitch, ctx, warns);
  num_field(layout, {"bottomBar", "button", "iconSize"}, &l.btnIcon, ctx, warns);  // d204
  if (const json::Value* v = dig(layout, {"bottomBar", "button", "circle"}))
    if (v->type == json::Type::Bool) l.btnCircle = v->boolean;  // d204：底栏按钮圆形开关
  num_field(layout, {"progress", "trackHeight"}, &l.trackH, ctx, warns);
  num_field(layout, {"progress", "radius"}, &t->shape.progressRadius, ctx, warns);
  num_field(layout, {"progress", "knobSize"}, &l.knobSize, ctx, warns);
  num_field(layout, {"progress", "knobSizeHover"}, &l.knobSizeHover, ctx, warns);
  num_field(layout, {"progress", "knobHaloSizeDrag"}, &l.knobHaloDrag, ctx, warns);
  num_field(layout, {"progress", "chapterTickWidth"}, &l.chapterTickW, ctx, warns);
  num_field(layout, {"progress", "chapterTickHeight"}, &l.chapterTickH, ctx, warns);
  num_field(layout, {"thumbPreview", "width"}, &l.thumbW, ctx, warns);
  num_field(layout, {"thumbPreview", "height"}, &l.thumbH, ctx, warns);
  num_field(layout, {"thumbPreview", "radius"}, &l.thumbRadius, ctx, warns);
  num_field(layout, {"thumbPreview", "gapAboveProgress"}, &l.thumbGapAbove, ctx, warns);
  // d520 皮肤级圆角：菜单 / OSD / 剪贴板提示条（直角皮肤全部归零用）
  num_field(layout, {"ctxMenu", "radius"}, &l.ctxRadius, ctx, warns);
  num_field(layout, {"osd", "radius"}, &l.osdRadius, ctx, warns);
  num_field(layout, {"promptBar", "barRadius"}, &l.promptBarRadius, ctx, warns);
  num_field(layout, {"promptBar", "btnRadius"}, &l.promptBtnRadius, ctx, warns);
  num_field(layout, {"volumeBar", "width"}, &l.volW, ctx, warns);
  num_field(layout, {"volumeBar", "height"}, &l.volH, ctx, warns);
  num_field(layout, {"volumeBar", "iconSize"}, &l.volIcon, ctx, warns);
  num_field(layout, {"volumeBar", "knobSize"}, &l.volKnob, ctx, warns);
  num_field(layout, {"volumeBar", "knobSizeHover"}, &l.volKnobHover, ctx, warns);
  num_field(layout, {"volumeBar", "hitPad"}, &l.volHitPad, ctx, warns);
  num_field(layout, {"timeText", "fontSize"}, &l.timeFont, ctx, warns);
  num_field(layout, {"speedControl", "fontSize"}, &l.speedFont, ctx, warns);
  num_field(layout, {"speedControl", "buttonWidth"}, &l.speedW, ctx, warns);
  num_field(layout, {"speedControl", "itemHeight"}, &l.speedItemH, ctx, warns);
  num_field(layout, {"speedControl", "menuPadY"}, &l.speedMenuPadY, ctx, warns);
  num_field(layout, {"playButtonCenter", "size"}, &l.centerBtnSize, ctx, warns);
  num_field(layout, {"playButtonCenter", "iconSize"}, &l.centerIconSize, ctx, warns);
  num_field(layout, {"border", "width"}, &l.borderWidth, ctx, warns);  // d198 三区块描边宽度
  // motion：毫秒 → 秒
  if (const json::Value* v = dig(layout, {"motion", "idleHideMs"}))
    if (v->type == json::Type::Number) l.idleHideSec = v->number / 1000.0;
  if (const json::Value* v = dig(layout, {"motion", "barHoverHideMs"}))
    if (v->type == json::Type::Number) l.barHoverHideSec = v->number / 1000.0;
  if (const json::Value* v = dig(layout, {"motion", "fadeMs"}))
    if (v->type == json::Type::Number) l.fadeSec = v->number / 1000.0;
  if (const json::Value* v = dig(layout, {"motion", "hoverFadeMs"}))
    if (v->type == json::Type::Number) l.hoverFadeSec = static_cast<float>(v->number / 1000.0);
  if (const json::Value* v = dig(layout, {"motion", "pressFadeMs"}))
    if (v->type == json::Type::Number) l.pressFadeSec = static_cast<float>(v->number / 1000.0);
  if (const json::Value* v = dig(layout, {"motion", "pressScale"}))
    if (v->type == json::Type::Number) l.btnPressScale = static_cast<float>(v->number);
  if (const json::Value* v = dig(layout, {"motion", "dblClickMs"}))
    if (v->type == json::Type::Number) l.dblClickSec = v->number / 1000.0;
}

// d193：视频区内嵌浮卡（stage: { inset, radius, border }）。inset>0 时画面收进内缩
// 圆角卡、卡外露 stageBg，border 为卡片描边（透明则不画）。
void apply_stage(Theme* t, const json::Value& stage, const char* ctx, std::vector<std::string>* warns) {
  if (stage.type != json::Type::Object) return;
  num_field(stage, {"inset"}, &t->layout.stageInset, ctx, warns);
  num_field(stage, {"radius"}, &t->layout.stageRadius, ctx, warns);
  if (const json::Value* v = stage.find("border")) {
    if (v->type != json::Type::String) {
      if (warns) warns->push_back(std::string(ctx) + ".stage.border: 非字符串");
    } else {
      NVGcolor c{};
      if (parse_color_checked(v->string, &c))
        t->stageBorder = c;
      else if (warns)
        warns->push_back(std::string(ctx) + ".stage.border: 颜色非法，保留默认");
    }
  }
  // fit: "cover"（短边填满/裁切）| "contain"（留边）—— 对应 mpv panscan
  if (const json::Value* v = stage.find("fit")) {
    if (v->type != json::Type::String) {
      if (warns) warns->push_back(std::string(ctx) + ".stage.fit: 非字符串");
    } else if (v->string == "cover") {
      t->layout.stageCover = true;
    } else if (v->string == "contain") {
      t->layout.stageCover = false;
    } else if (warns) {
      warns->push_back(std::string(ctx) + ".stage.fit: 需 cover|contain，保留默认");
    }
  }
}

bool parse_root(const std::string& path, json::Value* root, std::string* err) {
  std::string text;
  if (!platform::read_text_file(path, &text)) {
    if (err) *err = "无法读取文件: " + path;
    return false;
  }
  std::string jerr;
  if (!json::parse(text, root, &jerr, 4u * 1024u * 1024u)) {
    if (err) *err = "JSON 解析失败: " + jerr;
    return false;
  }
  if (root->type != json::Type::Object) {
    if (err) *err = "根不是对象";
    return false;
  }
  return true;
}

// schemaVersion 校验：> 支持上限（1）拒绝，避免按旧规则误读新文件。
bool check_version(const json::Value& root, std::string* err) {
  if (const json::Value* v = dig(root, {"meta", "schemaVersion"})) {
    if (v->type == json::Type::Number && v->number > 1.0) {
      if (err) *err = "schemaVersion 过新（支持 1）";
      return false;
    }
  }
  return true;
}

}  // namespace

static bool bundle_internal(const std::string& path, const Theme& base,
                            std::vector<NamedTheme>* out, Theme* layout_base_out,
                            std::vector<std::string>* warns, std::string* err) {
  json::Value root;
  if (!parse_root(path, &root, err)) return false;
  if (!check_version(root, err)) return false;
  const json::Value* skins = root.find("skins");
  if (!skins || skins->type != json::Type::Array || skins->array.empty()) {
    if (err) *err = "缺少 skins[]";
    return false;
  }
  // 全局 layout + stageBg 作为所有皮肤的基底
  Theme layout_base = base;
  if (const json::Value* layout = root.find("layout")) apply_layout(&layout_base, *layout, "layout", warns);
  if (const json::Value* sp = dig(root, {"stagePlaceholder", "bg"})) {
    if (sp->type == json::Type::String) {
      NVGcolor c{};
      if (parse_color_checked(sp->string, &c))
        layout_base.stageBg = c;
      else if (warns)
        warns->push_back("stagePlaceholder.bg: 颜色非法，保留默认");
    }
  }
  for (const json::Value& s : skins->array) {
    if (s.type != json::Type::Object) continue;
    NamedTheme nt;
    nt.theme = layout_base;
    if (const json::Value* id = s.find("id"))
      if (id->type == json::Type::String) nt.meta.id = id->string;
    if (nt.meta.id.empty()) {
      if (warns) warns->push_back("皮肤缺少 id，跳过");
      continue;
    }
    if (const json::Value* v = s.find("name"))
      if (v->type == json::Type::String) nt.meta.name = v->string;
    collect_localized_names(s, &nt.meta);
    if (skin_name_missing(nt.meta)) {
      if (warns) warns->push_back("皮肤[" + nt.meta.id + "] 缺 name/name[xx]，跳过");
      continue;
    }
    if (const json::Value* v = s.find("personality"))
      if (v->type == json::Type::String) nt.meta.personality = v->string;
    if (const json::Value* v = s.find("risk"))
      if (v->type == json::Type::String) nt.meta.risk = v->string;
    const std::string ctx = "skin[" + nt.meta.id + "]";
    if (const json::Value* sh = s.find("shape")) apply_shape(&nt.theme, *sh, ctx.c_str(), warns);
    if (const json::Value* co = s.find("colors")) apply_colors(&nt.theme, *co, ctx.c_str(), warns);
    if (const json::Value* lo = s.find("layout")) apply_layout(&nt.theme, *lo, ctx.c_str(), warns);
    if (const json::Value* st = s.find("stage")) apply_stage(&nt.theme, *st, ctx.c_str(), warns);
    out->push_back(std::move(nt));
  }
  if (layout_base_out) *layout_base_out = layout_base;
  return true;
}

bool load_skin_bundle(const std::string& path, const Theme& base,
                      std::vector<NamedTheme>* out, std::vector<std::string>* warns,
                      std::string* err) {
  return bundle_internal(path, base, out, nullptr, warns, err);
}

bool load_all_skins(const std::string& bundle_path, const std::string& user_dir,
                    const Theme& base, std::vector<NamedTheme>* out,
                    std::vector<std::string>* warns, std::string* err) {
  Theme layout_base = base;
  if (!bundle_internal(bundle_path, base, out, &layout_base, warns, err)) return false;
  // 用户目录：*.json，按文件名排序（稳定）；同名 id 覆盖内置。
  std::error_code ec;
  std::vector<std::string> files;
  if (std::filesystem::is_directory(user_dir, ec)) {
    for (const auto& e : std::filesystem::directory_iterator(user_dir, ec)) {
      if (!e.is_regular_file(ec)) continue;
      if (e.path().extension() == ".json") files.push_back(e.path().string());
    }
  }
  std::sort(files.begin(), files.end());
  for (const auto& f : files) {
    NamedTheme nt;
    std::string uerr;
    if (!load_skin_file(f, layout_base, &nt, warns, &uerr)) {
      if (warns) warns->push_back("用户皮肤跳过 " + f + "：" + uerr);
      continue;
    }
    bool replaced = false;
    for (auto& existing : *out) {
      if (existing.meta.id == nt.meta.id) {
        existing = std::move(nt);
        replaced = true;
        break;
      }
    }
    if (!replaced) out->push_back(std::move(nt));
    if (warns) warns->push_back("用户皮肤载入 " + nt.meta.id);
  }
  return true;
}

bool load_skin_file(const std::string& path, const Theme& base, NamedTheme* out,
                    std::vector<std::string>* warns, std::string* err) {
  json::Value root;
  if (!parse_root(path, &root, err)) return false;
  if (!check_version(root, err)) return false;
  *out = NamedTheme{};
  out->theme = base;
  if (const json::Value* v = root.find("id"))
    if (v->type == json::Type::String) out->meta.id = v->string;
  if (out->meta.id.empty()) {
    if (err) *err = "皮肤缺少 id";
    return false;
  }
  if (const json::Value* v = root.find("name"))
    if (v->type == json::Type::String) out->meta.name = v->string;
  collect_localized_names(root, &out->meta);
  if (skin_name_missing(out->meta)) {
    if (err) *err = "皮肤缺 name/name[xx]";
    return false;
  }
  if (const json::Value* v = root.find("personality"))
    if (v->type == json::Type::String) out->meta.personality = v->string;
  if (const json::Value* v = root.find("risk"))
    if (v->type == json::Type::String) out->meta.risk = v->string;
  if (const json::Value* sh = root.find("shape")) apply_shape(&out->theme, *sh, "skin", warns);
  if (const json::Value* co = root.find("colors")) apply_colors(&out->theme, *co, "skin", warns);
  if (const json::Value* lo = root.find("layout")) apply_layout(&out->theme, *lo, "skin", warns);
  if (const json::Value* st = root.find("stage")) apply_stage(&out->theme, *st, "skin", warns);
  return true;
}

}  // namespace fr
