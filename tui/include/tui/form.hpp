#pragma once
// tui/form.hpp - a keyboard-driven settings form.
//
// A Form is a vertical list of labeled fields. Fields have a type:
//   Text    - free-form string (edited inline via an embedded Input widget)
//   Secret  - like Text, but the value is masked with '*' when not editing
//   Int     - non-negative integer (digits only)
//   Toggle  - on/off, switched with Enter/Space/left/right
// A field may carry a tag (used by the app to map it back to config keys)
// and a group label shown as a dim header row before the first field of
// each group.
//
// Navigation: Up/Down move, PageUp/PageDown jump 10, Home/End jump to
// first/last field, Tab moves down, Shift+Tab moves up. Enter on a
// Text/Secret/Int field starts inline editing (Escape cancels, Enter
// commits); Enter on a Toggle flips it.
#include "tui/input.hpp"
#include "tui/screen.hpp"
#include "tui/widgets.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace tui {

enum class FieldKind : uint8_t { Text, Secret, Int, Toggle };

struct Field {
  std::string label;    // shown on the left, e.g. "model"
  FieldKind kind = FieldKind::Text;
  std::string value;    // Text/Secret/Int: current string; Toggle: "1"/"0"
  std::string tag;      // opaque id for the app
  std::string hint;     // dim suffix on the value line
};

// Returns: keys the form consumed (nav/editing). The caller still receives
// KeyEscape/KeyEnter for its own handling by the return flags below.
class Form {
 public:
  // Where a field row was drawn during the last render(), in absolute screen
  // coordinates — the app uses these to register mouse hit zones.
  struct FieldRect {
    int index = 0;  // field index
    int y = 0;      // absolute screen row
    int x = 0;      // absolute screen column (row start)
    int w = 0;      // width in columns
  };

  void setFields(std::vector<Field> fields);
  void setGroup(std::string const& name, size_t firstIndex, size_t count);

  int selected() const { return selected_; }
  Field const* selectedField() const;
  int count() const { return (int)fields_.size(); }
  // Copy of the current field values (committed; any in-progress edit is
  // committed by commitEditing() first).
  std::vector<Field> fieldsSnapshot() const { return fields_; }
  // Row rectangles recorded by the last render() call (absolute coords).
  std::vector<FieldRect> const& rowRects() const { return rowRects_; }

  // Move the selection (clamped); safe for mouse-driven selection.
  void setSelected(int i);
  // Act on the selected field as if Enter was pressed: flips a Toggle,
  // starts inline editing for Text/Secret/Int. Returns true when editing
  // was started.
  bool activateSelected();
  // Select then act — the mouse-click entry point.
  bool clickRow(int i) { setSelected(i); return activateSelected(); }
  // Scroll the visible window by `lines` field rows (mouse wheel).
  void scroll(int lines);

  // True while inline editing is active (value is being typed).
  bool editing() const { return editing_; }
  // Call this after the app handled a commit (KeyEnter consumed) to leave
  // editing mode; the committed value is already stored in the field.
  void commitEditing();
  void cancelEditing();

  bool handle(Event const& e);
  // Render the form into `box`. The last row is a description line showing the
  // selected field's hint; group headers and a rail on the selected row provide
  // structure without a surrounding frame. `toggleSt` colors an enabled
  // toggle's marker (defaults to `focusSt`). All styles should carry the
  // surface background the form sits on when that surface is a painted card.
  void render(Screen& s, Rect box, Style labelSt, Style valueSt, Style focusSt,
              Style groupSt, Style hintSt, Style editSt, Style cursorSt,
              Style toggleSt = {});

 private:
  void clampSelected();
  // Copy the editor buffer into the field, sanitizing by kind (Int strips
  // everything but digits). Shared by commitEditing() and the in-handle Enter.
  void applyEditor(Field& f);
  int topVisible_ = 0;
  int selected_ = 0;
  bool editing_ = false;
  Input editor_;
  std::vector<Field> fields_;
  std::vector<FieldRect> rowRects_;  // filled by render()
  int lastVisibleRows_ = 1;          // field rows per page, from the last render
  std::vector<std::pair<std::string, size_t>> groups_;  // (label, firstIndex)
  size_t groupEnd(size_t g) const {
    return (g + 1 < groups_.size()) ? groups_[g + 1].second : fields_.size();
  }
};

}  // namespace tui
