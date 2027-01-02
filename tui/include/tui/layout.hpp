#pragma once
#include "tui/screen.hpp"
#include "tui/input.hpp"
#include <limits>
#include <utility>
#include <vector>

namespace tui {

// ---------------------------------------------------------------------------
// Layout primitives: immutable Rect math + a small flex box solver.
// ---------------------------------------------------------------------------

// Shrink a rect by the given cells on each edge (never below zero size).
Rect inset(Rect r, int top, int right, int bottom, int left);
// Center a w x h box inside `box`, clamped so it stays inside.
Rect center(Rect box, int w, int h);

enum class Dir { Row, Column };

// One flex child: `basis` is its preferred size, `weight` distributes any
// leftover (or deficit) space, `min`/`max` clamp the final extent.
struct Constraint {
  int basis = 0;
  double weight = 1.0;
  int min = 0;
  int max = std::numeric_limits<int>::max() / 4;
};

// Lay out `kids` inside `box` along `dir`, separated by `gap` cells.
// Honors min/max even when the box is too small (later children clamp to 0
// rather than overflowing the parent). Returns one Rect per child.
std::vector<Rect> flex(Rect box, Dir dir, std::vector<Constraint> const& kids, int gap = 0);

// ---------------------------------------------------------------------------
// SplitPane: two panels separated by a movable divider.
// The divider responds to mouse drag (left press + motion/release inside the
// divider cell) and keyboard (Ctrl+Left/Right for Row, Ctrl+Up/Down for Column).
// `ratio` is the fraction of the main axis given to the first pane.
// ---------------------------------------------------------------------------
class SplitPane {
 public:
  SplitPane(Dir dir = Dir::Row, double ratio = 0.5, double minRatio = 0.15,
            double maxRatio = 0.85)
      : dir_(dir), ratio_(ratio), minRatio_(minRatio), maxRatio_(maxRatio) {}

  void setBox(Rect r) { box_ = r; }
  Rect box() const { return box_; }
  void setRatio(double r);
  double ratio() const { return ratio_; }
  void setDirection(Dir d) { dir_ = d; }
  Dir direction() const { return dir_; }

  Rect first() const;
  Rect second() const;
  Rect divider() const;

  // Returns true if the event affected the split.
  bool handle(Event const& e);
  void renderDivider(Screen& s, Style normal, Style active);

 private:
  void dragTo(int pos);
  Dir dir_ = Dir::Row;
  double ratio_ = 0.5;
  double minRatio_ = 0.15;
  double maxRatio_ = 0.85;
  Rect box_;
  bool dragging_ = false;
};

}  // namespace tui
