// SEQ 1 / 2 — patterns, the eight steps, and the same five-row bank as the
// oscillator, except the mode column picks a destination inside the sequencer
// rather than a modulation type.
#include "../../../fonts/phx_glyphs.h"
#include "../../core/model.h"
#include "../components/mod_bank_view.h"
#include "../components/param_hint.h"
#include "../components/row_nav.h"
#include "pages.h"

namespace {

constexpr int kPatRow = 0;    // PATTERN | BANK
constexpr int kStepRow = 1;   // eight steps, one field each
constexpr int kGateRow = 2;   // gate source, div, direction, range, chance
constexpr int kBankRow0 = 3;  // first attenuverter row

constexpr uint8_t kFields[] = {2, kSeqSteps, 5, 2, 2, 2, 2, 2};
constexpr int kRows = static_cast<int>(sizeof(kFields) / sizeof(kFields[0]));

// Screen rows.
constexpr int kScrPat = 1;
constexpr int kScrBarTop = 3;
constexpr int kScrNote = 5;
constexpr int kScrHead = 6;
constexpr int kScrGate = 7;
constexpr int kScrBank = 8;

class SeqPage : public IPage {
 public:
  explicit SeqPage(PhoenixModel& m) : model_(m) { nav_.configure(kFields, kRows); }

  const char* title() const override { return which_ == 0 ? "SEQ-1" : "SEQ-2"; }
  // Not in TARTINATOR: the sequencers are pitch, and nothing there has a
  // pitch to give it to.
  bool availableIn(uint8_t mode) const override { return mode == MODE_ADVANCED; }
  int subPageCount() const override { return 2; }
  int subPage() const override { return which_; }
  void setSubPage(int i) override { which_ = i & 1; }
  const char* subPageDots() const override { return "1 2"; }

  void draw(TextScreen& scr) override {
    Seq& s = model_.seq[which_];
    drawPatternRow(scr, s);
    drawSteps(scr, s);
    drawGateRow(scr, s);

    int focus_row = nav_.row() >= kBankRow0 ? nav_.row() - kBankRow0 : -1;
    drawModBank(scr, kScrBank, s.mod, kSeqModRows, focus_row, nav_.field(),
                kSeqDestLabel, "DEST", kBankRow0);

  }

  ParamHint focusedHint() const override {
    const Seq& s = model_.seq[which_];
    if (nav_.row() == kGateRow) {
      switch (nav_.field()) {
        case 1: return ParamHint{HINT_DIVIDE, static_cast<float>(s.div)};
        // RANGE is octaves, so it draws as the interval it spans.
        case 3: return ParamHint{HINT_INTERVAL, std::exp2(static_cast<float>(s.range))};
        case 4: return ParamHint{HINT_CHANCE, s.chance};
        default: return ParamHint{};
      }
    }
    if (nav_.row() == kStepRow) {
      int8_t n = s.notes()[nav_.field()];
      if (n < 0) return ParamHint{};      // a rest has no height to show
      return ParamHint{HINT_MIX, static_cast<float>(n) / static_cast<float>(kSeqNoteMax)};
    }
    return ParamHint{};
  }

  void setCursor(int row, int field) override { nav_.setCursor(row, field); }
  void setFieldValue(int row, int field, int value) override {
    if (row != kPatRow) return;
    if (field == 0) model_.seq[which_].pat = value;
    else model_.seq[which_].bank = value;
  }
  int focusedField() const override { return nav_.field(); }

  bool handleKey(const UIEvent& in) override {
    UIEvent ev = in;
    // A step pair becomes a left/right carrying its granularity.
    if (!nav_.mapFieldKey(ev) && nav_.handleNavKey(ev)) return true;
    Seq& s = model_.seq[which_];

    if (nav_.row() >= kBankRow0) {
      return editModRow(ev, s.mod[nav_.row() - kBankRow0], nav_.field(), DEST_COUNT);
    }
    if (nav_.row() == kStepRow && ev.code == KEY_BACKSPACE) {
      s.editNotes()[nav_.field()] = -1;  // rest
      return true;
    }
    if (ev.code != KEY_LEFT && ev.code != KEY_RIGHT) return false;
    int dir = ev.code == KEY_RIGHT ? 1 : -1;

    switch (nav_.row()) {
      case kPatRow:
        if (nav_.field() == 0) s.pat = (s.pat + kSeqPatterns + dir) % kSeqPatterns;
        else s.bank = (s.bank + kSeqBanks + dir) % kSeqBanks;
        return true;
      case kStepRow: {
        int8_t& n = s.editNotes()[nav_.field()];
        // From a rest the first press lands on middle, rather than crawling up
        // from nothing.
        if (n < 0) {
          n = kSeqNoteMid;
        } else {
          n = static_cast<int8_t>(n + dir * stepInt(1, ev.step));
          if (n < kSeqNoteMin) n = kSeqNoteMin;
          if (n > kSeqNoteMax) n = kSeqNoteMax;
        }
        return true;
      }
      case kGateRow:
        editGate(s, dir, ev.step);
        return true;
      default:
        return false;
    }
  }

  bool toggleField() override {
    Seq& s = model_.seq[which_];
    if (nav_.row() >= kBankRow0) {
      ModRow& m = s.mod[nav_.row() - kBankRow0];
      m.on = !m.on;
      return true;
    }
    if (nav_.row() == kStepRow) {
      // A step is on or it is a rest; SPACE is the natural key for that.
      int8_t& n = s.editNotes()[nav_.field()];
      n = n < 0 ? kSeqNoteMid : -1;
      return true;
    }
    return false;
  }

  void zeroField() override {
    Seq& s = model_.seq[which_];
    switch (nav_.row()) {
      case kPatRow:
        if (nav_.field() == 0) s.pat = 0; else s.bank = 0;
        break;
      case kStepRow:
        s.editNotes()[nav_.field()] = -1;   // a step's zero is a rest
        break;
      case kGateRow: zeroGateField(s); break;
      default: zeroModField(s.mod[nav_.row() - kBankRow0], nav_.field()); break;
    }
  }

  void randomizeField() override {
    Seq& s = model_.seq[which_];
    switch (nav_.row()) {
      case kPatRow:
        if (nav_.field() == 0) s.pat = static_cast<int>(model_.random() % kSeqPatterns);
        else s.bank = static_cast<int>(model_.random() % kSeqBanks);
        break;
      case kStepRow:
        s.editNotes()[nav_.field()] = randomNote();
        break;
      case kGateRow: randomGateField(s); break;
      default: {
        ModRow& m = s.mod[nav_.row() - kBankRow0];
        if (nav_.field() == MOD_FIELD_MODE) {
          m.mode = static_cast<uint8_t>(model_.random() % DEST_COUNT);
        } else {
          m.amount = model_.randomUnit() * 2.0f - 1.0f;
        }
        break;
      }
    }
  }

  void zeroPage() override {
    Seq& s = model_.seq[which_];
    int8_t* notes = s.editNotes();
    for (int i = 0; i < kSeqSteps; ++i) notes[i] = -1;
    zeroGate(s);
    for (int i = 0; i < kSeqModRows; ++i) zeroModRow(s.mod[i]);
  }

  // The middle of each field's range. I and P are its two ends, so O
  // completes them rather than repeating I, which on a field that only
  // runs upward from zero is exactly what it used to do.
  void midField() override {
    Seq& s = model_.seq[which_];
    switch (nav_.row()) {
      case kPatRow:
        if (nav_.field() == 0) s.pat = kSeqPatterns / 2; else s.bank = kSeqBanks / 2;
        break;
      case kStepRow:
        s.editNotes()[nav_.field()] = kSeqNoteMid;
        break;
      case kGateRow: midGateField(s); break;
      default:
        midModField(s.mod[nav_.row() - kBankRow0], nav_.field(), DEST_COUNT);
        break;
    }
  }

  void maxField() override {
    Seq& s = model_.seq[which_];
    switch (nav_.row()) {
      case kPatRow:
        if (nav_.field() == 0) s.pat = kSeqPatterns - 1; else s.bank = kSeqBanks - 1;
        break;
      case kStepRow:
        s.editNotes()[nav_.field()] = kSeqNoteMax;
        break;
      case kGateRow: maxGateField(s); break;
      default:
        maxModField(s.mod[nav_.row() - kBankRow0], nav_.field(), DEST_COUNT);
        break;
    }
  }

  void minField() override {
    Seq& s = model_.seq[which_];
    // Only the attenuverters invert; a step's note and the gate settings all
    // bottom out at the origin O already reaches.
    if (nav_.row() >= kBankRow0) {
      minModField(s.mod[nav_.row() - kBankRow0], nav_.field());
      return;
    }
    zeroField();
  }

  void minPage() override {
    zeroPage();
    Seq& s = model_.seq[which_];
    for (int i = 0; i < kSeqModRows; ++i) minModRow(s.mod[i]);
  }

  void maxPage() override {
    Seq& s = model_.seq[which_];
    int8_t* notes = s.editNotes();
    for (int i = 0; i < kSeqSteps; ++i) notes[i] = kSeqNoteMax;
    maxGate(s);
    for (int i = 0; i < kSeqModRows; ++i) maxModRow(s.mod[i], DEST_COUNT);
  }

  void randomizeRow() override { nav_.forEachField([this] { randomizeField(); }); }

  void randomizePage() override {
    Seq& s = model_.seq[which_];
    int8_t* notes = s.editNotes();
    for (int i = 0; i < kSeqSteps; ++i) notes[i] = randomNote();
    randomGate(s);
    for (int i = 0; i < kSeqModRows; ++i) {
      s.mod[i].amount = model_.randomUnit() * 2.0f - 1.0f;
      s.mod[i].mode = static_cast<uint8_t>(model_.random() % DEST_COUNT);
    }
  }
 private:
  int8_t randomNote() {
    if (model_.random() % 5u == 0) return -1;  // one step in five is a rest
    // Around the centre rather than the whole span: the extremes are where a
    // pattern stops sounding like a pattern.
    return static_cast<int8_t>(kSeqNoteMid - 25 + model_.random() % 50u);
  }

  // PATTERNS 1-8 and BANK A-D. The selected slot is a filled plate rather than
  // an outline, so it reads at a glance.
  void drawPatternRow(TextScreen& scr, const Seq& s) {
    bool rf = nav_.atRow(kPatRow);
    uint8_t bg = rowBg(rf);
    if (rf) scr.highlight(1, kScrPat, kScreenCols - 2, PEN_PANEL);

    scr.text(1, kScrPat, "PAT", PEN_DIM, bg);
    for (int i = 0; i < kSeqPatterns; ++i) {
      bool sel = i == s.pat;
      bool cursor = nav_.at(kPatRow, 0) && sel;
      // Each slot claims its own cell, so clicking slot 5 selects pattern 5.
      scr.markField(5 + i * 2, kScrPat, 1, kPatRow, 0, i);
      scr.put(5 + i * 2, kScrPat, static_cast<uint8_t>('1' + i),
              sel ? PEN_BG : PEN_DIM, cursor ? PEN_HOT : (sel ? PEN_EMBER : bg));
    }
    scr.text(23, kScrPat, "BANK", PEN_DIM, bg);
    for (int b = 0; b < kSeqBanks; ++b) {
      bool sel = b == s.bank;
      bool cursor = nav_.at(kPatRow, 1) && sel;
      scr.markField(28 + b * 2, kScrPat, 1, kPatRow, 1, b);
      scr.put(28 + b * 2, kScrPat, static_cast<uint8_t>('A' + b),
              sel ? PEN_BG : PEN_DIM, cursor ? PEN_HOT : (sel ? PEN_COOL : bg));
    }
  }

  void drawSteps(TextScreen& scr, const Seq& s) {
    const int8_t* notes = s.notes();
    bool rf = nav_.atRow(kStepRow);
    for (int i = 0; i < kSeqSteps; ++i) {
      // Two, not three: 100 is three characters wide, and the last step
      // starting at 38 would have its final digit clipped off the edge.
      int col = 2 + i * 5;
      bool on = notes[i] >= 0;
      bool here = i == s.step;
      bool cursor = rf && nav_.field() == i;
      uint8_t pen = here ? PEN_HOT : PEN_COOL;
      // The bars are part of the step: clicking one reaches its note.
      scr.markField(col, kScrBarTop, 2, kStepRow, i);
      scr.markField(col, kScrBarTop + 1, 2, kStepRow, i);

      if (on) {
        // Two cells give the pattern enough vertical presence to read as a
        // shape rather than a row of specks.
        // The whole 12..96 span, not just the middle of it: mapping 24..72
        // left the bottom and top thirds drawing an identical bar while the
        // number kept moving, which is what makes the floor look like a bug.
        float v = static_cast<float>(notes[i] - kSeqNoteMin) /
                  static_cast<float>(kSeqNoteMax - kSeqNoteMin);
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        int lvl = static_cast<int>(v * 14.0f + 0.5f);
        scr.put(col, kScrBarTop, phx_glyphs::bar(lvl > 7 ? lvl - 7 : 0),
                lvl > 7 ? pen : PEN_FAINT);
        scr.put(col, kScrBarTop + 1, phx_glyphs::bar(lvl > 7 ? 7 : lvl), pen);
        drawFieldF(scr, col, kScrNote, kStepRow, i, here ? PEN_BRIGHT : PEN_TEXT,
                   cursor, PEN_BG, "%d", notes[i]);
      } else {
        scr.put(col, kScrBarTop + 1, phx_glyphs::kBlockDim, PEN_FAINT);
        drawField(scr, col, kScrNote, kStepRow, i, "--", PEN_FAINT, cursor, PEN_BG);
      }
      if (here) scr.put(col, kScrHead, phx_glyphs::kTriUp, PEN_HOT);
    }
  }

  void drawGateRow(TextScreen& scr, const Seq& s) {
    bool rf = nav_.atRow(kGateRow);
    uint8_t bg = rowBg(rf);
    if (rf) scr.highlight(1, kScrGate, kScreenCols - 2, PEN_PANEL);

    scr.text(1, kScrGate, "GATE", PEN_DIM, bg);
    drawField(scr, 6, kScrGate, kGateRow, 0, kGateLabel[s.clock_src], PEN_HOT,
              nav_.at(kGateRow, 0), bg);
    drawFieldF(scr, 17, kScrGate, kGateRow, 1, PEN_HOT, nav_.at(kGateRow, 1), bg, "/%d", s.div);
    drawField(scr, 21, kScrGate, kGateRow, 2, kSeqDirLabel[s.dir], PEN_HOT, nav_.at(kGateRow, 2), bg);
    drawFieldF(scr, 27, kScrGate, kGateRow, 3, PEN_HOT, nav_.at(kGateRow, 3), bg, "%doct", s.range);
    drawFieldF(scr, 34, kScrGate, kGateRow, 4, PEN_VIOLET, nav_.at(kGateRow, 4), bg, "%d%%",
               static_cast<int>(s.chance * 100.0f));
  }

  void editGate(Seq& s, int dir, StepSize step) {
    switch (nav_.field()) {
      case 0: s.clock_src = stepGate(s.clock_src, dir, model_.machine_mode); break;
      case 1: s.div = clampRatioTerm(s.div + dir * stepInt(1, step)); break;
      case 2: s.dir = static_cast<uint8_t>((s.dir + DIR_COUNT + dir) % DIR_COUNT); break;
      case 3:
        {
          int i = seqRangeIndex(s.range) + dir;
          if (i < 0) i = 0;
          if (i >= kSeqRangeCount) i = kSeqRangeCount - 1;
          s.range = kSeqRangeOct[i];
        }
        break;
      default:
        adjustUnit(&s.chance, dir, step);
        break;
    }
  }

  // A gate source and a direction have no zero, so they go to the first entry
  // in their list; the divider and the range go to 1.
  void zeroGate(Seq& s) {
    s.clock_src = GATE_CMP_GT;
    s.div = 1;
    s.dir = DIR_FWD;
    s.range = 1;
    s.chance = 0.0f;
  }

  // O acts on one field, so it needs the single-field version. Zeroing the
  // whole row from a cursor sitting on one of its five values would make the
  // cursor position a lie, the same way it did on the modulation banks.
  void zeroGateField(Seq& s) {
    switch (nav_.field()) {
      case 0: s.clock_src = GATE_CMP_GT; break;
      case 1: s.div = 1; break;
      case 2: s.dir = DIR_FWD; break;
      case 3: s.range = 1; break;
      default: s.chance = 0.0f; break;
    }
  }

  void maxGate(Seq& s) {
    s.clock_src = lastGate(model_.machine_mode);
    s.div = kRatioMax;
    s.dir = DIR_COUNT - 1;
    s.range = kSeqRangeOct[kSeqRangeCount - 1];
    s.chance = 1.0f;
  }

  // The middle of each gate-row field. Page-local, so the generated midField
  // above has something to call other than the max one.
  void midGateField(Seq& s) {
    switch (nav_.field()) {
      case 0: s.clock_src = midGate(model_.machine_mode); break;
      case 1: s.div = kRatioMax / 2; break;
      case 2: s.dir = DIR_COUNT / 2; break;
      case 3: s.range = kSeqRangeOct[kSeqRangeCount / 2]; break;
      default: s.chance = 0.5f; break;
    }
  }

  void maxGateField(Seq& s) {
    switch (nav_.field()) {
      case 0: s.clock_src = lastGate(model_.machine_mode); break;
      case 1: s.div = kRatioMax; break;
      case 2: s.dir = DIR_COUNT - 1; break;
      case 3: s.range = kSeqRangeOct[kSeqRangeCount - 1]; break;
      default: s.chance = 1.0f; break;
    }
  }

  void randomGateField(Seq& s) {
    switch (nav_.field()) {
      case 0: s.clock_src = rollGate(model_.random(), model_.machine_mode); break;
      case 1: s.div = randomRatioTerm(model_.randomUnit()); break;
      case 2: s.dir = static_cast<uint8_t>(model_.random() % DIR_COUNT); break;
      case 3: s.range = kSeqRangeOct[model_.random() % kSeqRangeCount]; break;
      default: s.chance = 0.4f + model_.randomUnit() * 0.6f; break;
    }
  }

  void randomGate(Seq& s) {
    s.clock_src = rollGate(model_.random(), model_.machine_mode);
    s.div = randomRatioTerm(model_.randomUnit());
    s.dir = static_cast<uint8_t>(model_.random() % DIR_COUNT);
    s.chance = 0.4f + model_.randomUnit() * 0.6f;
  }

  PhoenixModel& model_;
  RowNav nav_;
  int which_ = 0;
};

}  // namespace

std::unique_ptr<IPage> makeSeqPage(PhoenixModel& m) {
  return std::unique_ptr<IPage>(new SeqPage(m));
}
