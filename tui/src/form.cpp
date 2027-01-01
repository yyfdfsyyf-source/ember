#include "tui/form.hpp"
#include "tui/utf8.hpp"
#include <algorithm>
#include <cstring>

namespace tui {

void Form::setFields(std::vector<Field> fields) {
  fields_ = std::move(fields);
  groups_.clear();
  rowRects_.clear();
  selected_ = 0;
  topVisible_ = 0;
  editing_ = false;
  clampSelected();
}

void Form::setGroup(std::string const& name, size_t firstIndex, size_t count) {
  // The header renders at firstIndex; count is validated so a bad call cannot
  // register a header for an empty or out-of-range span.
  if (count == 0 || firstIndex >= fields_.size()) return;
  groups_.push_back({name, firstIndex});
}

Field const* Form::selectedField() const {
  if (selected_ < 0 || selected_ >= (int)fields_.size()) return nullptr;
  return &fields_[selected_];
}

void Form::setSelected(int i) {
  if (editing_) commitEditing();  // moving away commits an in-progress edit
  selected_ = i;
  clampSelected();
}

bool Form::activateSelected() {
  if (selected_ < 0 || selected_ >= (int)fields_.size()) return false;
  Field& f = fields_[selected_];
  if (f.kind == FieldKind::Toggle) {
    f.value = (f.value == "1") ? "0" : "1";
    return false;
  }
  editor_.setText(f.value);
  editor_.setCursor((int)f.value.size());
  editing_ = true;
  return true;
}

void Form::scroll(int lines) {
  if (lines == 0) return;
  int maxTop = (int)fields_.size() - lastVisibleRows_;
  if (maxTop < 0) maxTop = 0;
  topVisible_ += lines;
  if (topVisible_ > maxTop) topVisible_ = maxTop;
  if (topVisible_ < 0) topVisible_ = 0;
  // keep the selection inside the window
  if (selected_ < topVisible_) selected_ = topVisible_;
  if (selected_ >= topVisible_ + lastVisibleRows_)
    selected_ = topVisible_ + lastVisibleRows_ - 1;
  clampSelected();
}

void Form::clampSelected() {
  if (selected_ < 0) selected_ = 0;
  if (selected_ >= (int)fields_.size() && !fields_.empty()) {
    selected_ = (int)fields_.size() - 1;
  }
  if (fields_.empty()) selected_ = 0;
}

void Form::applyEditor(Field& f) {
  f.value = editor_.text();
  if (f.kind == FieldKind::Int) {
    // The header promises "non-negative integer (digits only)" — enforce it
    // at commit instead of trusting the editor.
    std::string digits;
    for (char c : f.value)
      if (c >= '0' && c <= '9') digits += c;
    f.value = std::move(digits);
  }
}

void Form::commitEditing() {
  if (!editing_) return;
  if (selected_ >= 0 && selected_ < (int)fields_.size()) applyEditor(fields_[selected_]);
  editing_ = false;
}

void Form::cancelEditing() {
  if (!editing_) return;
  editor_.setText(fields_[selected_].value);
  editing_ = false;
}

bool Form::handle(Event const& e) {
  if (e.type != EventType::Key) return false;

  // ---- inline editing mode: forward to the editor -------------------------
  if (editing_) {
    if (e.ch == KeyEscape) { cancelEditing(); return true; }
    if (e.ch == KeyEnter || e.ch == KeyCtrlJ) {
      applyEditor(fields_[selected_]);
      editor_.consumeEnter();
      editing_ = false;
      return true;
    }
    editor_.handle(e);
    return true;
  }

  // ---- navigation ---------------------------------------------------------
  bool consumed = true;
  switch (e.ch) {
    case KeyUp:
      if (selected_ > 0) { selected_--; clampSelected(); }
      break;
    case KeyDown:
      if (selected_ + 1 < (int)fields_.size()) { selected_++; clampSelected(); }
      break;
    case KeyPageUp:
      selected_ -= 10; clampSelected();
      break;
    case KeyPageDown:
      selected_ += 10; clampSelected();
      break;
    case KeyHome:
      selected_ = 0;
      break;
    case KeyEnd:
      selected_ = (int)fields_.size() - 1; clampSelected();
      break;
    case KeyTab:
      if (selected_ + 1 < (int)fields_.size()) { selected_++; clampSelected(); }
      break;
    case KeyBackTab:
      if (selected_ > 0) { selected_--; clampSelected(); }
      break;
    case KeyEnter:
    case KeyCtrlM:
    case KeyCtrlJ:  // LF, aliased to Enter by some terminals
      if (selected_ < (int)fields_.size()) {
        Field& f = fields_[selected_];
        if (f.kind == FieldKind::Toggle) {
          f.value = (f.value == "1") ? "0" : "1";
        } else {
          editor_.setText(f.value);
          editor_.setCursor((int)f.value.size());
          editing_ = true;
        }
      }
      break;
    default:
      if (e.ch == ' ' || e.ch == KeyLeft || e.ch == KeyRight) {
        if (selected_ < (int)fields_.size()) {
          Field& f = fields_[selected_];
          if (f.kind == FieldKind::Toggle) {
            f.value = (f.value == "1") ? "0" : "1";
          } else if (e.ch == ' ') {
            editor_.setText(f.value);
            editor_.setCursor((int)f.value.size());
            editing_ = true;
          }
        }
      } else {
        consumed = false;
      }
      break;
  }
  return consumed;
}

// Trim `s` to at most `maxCols` display columns without splitting a UTF-8
// sequence or a wide glyph (cjk/emoji), matching what Screen::putText draws.
static std::string trimCols(std::string const& s, int maxCols) {
  if (maxCols <= 0) return {};
  std::string out;
  int col = 0;
  for (size_t i = 0; i < s.size();) {
    size_t used = 0;
    uint32_t cp = utf8Decode(s.data() + i, s.size() - i, used);
    if (used == 0) used = 1;
    int w = charWidth(cp);
    if (col + w > maxCols) break;
    out.append(s, i, used);
    col += w;
    i += used;
  }
  return out;
}

void Form::render(Screen& s, Rect box, Style labelSt, Style valueSt, Style focusSt,
                  Style groupSt, Style hintSt, Style editSt, Style cursorSt,
                  Style toggleSt) {
  if (toggleSt.v == 0) toggleSt = focusSt;
  // Row wipes must keep the surface background when the form sits on a painted
  // card; an empty Cell would punch transparent holes through that card.
  Cell wipe;
  {
    Style base = labelSt.bgColor().mode() ? labelSt
                 : (valueSt.bgColor().mode() ? valueSt : focusSt);
    if (base.bgColor().mode()) wipe.st = Style::plain().bg(base.bgColor());
  }
  // compute label column width (display width, not bytes — CJK labels).
  // +3 keeps at least one blank column between the widest label and its value.
  int labelW = 0;
  for (auto const& f : fields_) labelW = std::max(labelW, utf8Width(f.label));
  labelW += 3;
  if (labelW > box.w - 4 && box.w > 4) labelW = box.w - 4;
  if (labelW < 1) labelW = 1;

  // One row reserved at the bottom for the selected field's description.
  int rows = box.h - 1;
  if (rows < 1) rows = 1;
  lastVisibleRows_ = rows;
  // scroll so the selected field is visible
  if (selected_ < topVisible_) topVisible_ = selected_;
  if (selected_ >= topVisible_ + rows) topVisible_ = selected_ - rows + 1;
  if (topVisible_ < 0) topVisible_ = 0;

  // group header rows: collect a flat list of (type, idx) rows
  struct Row {
    bool isGroup;
    size_t idx;
    std::string label;
  };
  std::vector<Row> rowsList;
  size_t gi = 0;
  for (size_t i = 0; i < fields_.size(); i++) {
    while (gi < groups_.size() && groups_[gi].second <= i) {
      rowsList.push_back({true, 0, groups_[gi].first});
      gi++;
    }
    rowsList.push_back({false, i, {}});
  }
  while (gi < groups_.size()) { rowsList.push_back({true, 0, groups_[gi].first}); gi++; }

  // find the row index of the selected field
  int selRow = -1;
  int rowIdx = 0;
  for (auto const& r : rowsList) {
    if (!r.isGroup && r.idx == (size_t)selected_) { selRow = rowIdx; break; }
    rowIdx++;
  }
  if (selRow >= topVisible_ + rows) topVisible_ = selRow - rows + 1;
  if (selRow < topVisible_) topVisible_ = selRow;
  if (topVisible_ < 0) topVisible_ = 0;

  // draw visible rows
  int y = 0;
  rowRects_.clear();
  for (size_t k = (size_t)topVisible_; k < rowsList.size() && y < rows; k++) {
    Row const& r = rowsList[k];
    int ry = box.y + y;
    // Wipe the row first so a shorter value/hint cannot leave this row's
    // previous-frame tail (Screen is an accumulation buffer; see
    // drawTextView for the same issue).
    s.fill(Rect(box.x, ry, box.w, 1), wipe);
    if (r.isGroup) {
      // Group headers: a dim "▍" marker plus the name, not a boxed label.
      s.putText(box.x, ry, "\xE2\x96\x8D ", groupSt);
      s.putText(box.x + 2, ry, r.label.c_str(), groupSt);
      y++;
      continue;
    }
    rowRects_.push_back({(int)r.idx, ry, box.x, box.w});
    Field const& f = fields_[r.idx];
    bool isSel = (int)r.idx == selected_;
    // Selection is a thin rail + brighter label, never a full inverted row;
    // the description lives on the reserved bottom line instead.
    if (isSel) {
      s.put(box.x, ry, 0x2503, toggleSt);  // ┃
    }
    int labelX = box.x + 2;
    Style ls = isSel ? focusSt : labelSt;
    s.putText(labelX, ry, trimCols(f.label, labelW - 2).c_str(), ls);
    int vx = box.x + labelW;
    int vw = box.x + box.w - vx;
    if (vw < 1) { y++; continue; }
    if (isSel && editing_) {
      // inline editor for this field
      editor_.setBox(Rect(vx, ry, vw, 1));
      char const* prompt = "";
      editor_.render(s, prompt, editSt, editSt, cursorSt);
    } else {
      std::string val = f.value;
      if (f.kind == FieldKind::Secret && !val.empty())
        val = std::string(val.size(), '*');
      if (f.kind == FieldKind::Toggle) {
        bool on = (f.value == "1");
        val = on ? "\xE2\x97\x89 on" : "\xE2\x97\x8B off";  // ● / ○
        Style ts = on ? toggleSt : hintSt;
        s.putText(vx, ry, trimCols(val, vw).c_str(), isSel ? focusSt : ts);
        y++;
        continue;
      }
      s.putText(vx, ry, trimCols(val, vw).c_str(), isSel ? focusSt : valueSt);
    }
    y++;
  }
  if (y < rows)
    s.fill(Rect(box.x, box.y + y, box.w, rows - y), wipe);

  // Description line for the selected field: its hint, or a short kind tag.
  int dy = box.y + rows;
  s.fill(Rect(box.x, dy, box.w, 1), wipe);
  Field const* sel = selectedField();
  if (sel) {
    std::string desc = sel->hint;
    if (desc.empty()) {
      switch (sel->kind) {
        case FieldKind::Secret: desc = "secret · value hidden"; break;
        case FieldKind::Int: desc = "number · digits only"; break;
        case FieldKind::Toggle: desc = "toggle · Enter / Space"; break;
        default: desc = "text · Enter to edit, Esc to cancel"; break;
      }
    }
    if (sel->kind == FieldKind::Toggle)
      desc += "   (Enter/Space to toggle)";
    s.putText(box.x + 2, dy, trimCols(desc, box.w - 4).c_str(), hintSt);
  }
}

}  // namespace tui
