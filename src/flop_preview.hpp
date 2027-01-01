// A flop strategy in seconds (#914): a small, approximate solve of a flop tree, shown while the exact one
// builds and runs. Nothing of it reaches the exact solve.
//
// The flop is solved hand by hand. The turn and river keep no strategy per board: every betting line has one,
// by how strong a hand is on the board it is on, shared by all the runouts, so the tables take megabytes
// where the tree takes gigabytes. An iteration deals a few turn and river cards. What they say is only the
// difference that betting makes against checking down, which is exact, so a few cards an iteration are enough.
//
// The idea of a separate fast flop engine with shared later streets came from Riffle
// (https://github.com/rwt-9829/riffle); the method and the code here are our own.
#pragma once
#include <string>
#include <vector>

#include "game.hpp"

namespace pio {

struct FlopPreviewOptions {
  // It stops after `seconds` (the setup counts), or after `iterations` if they are done first: with time to spare
  // the same result on every run, whatever the thread count. Short of kEnough iterations it takes up to
  // kPatience times as long, and it fails if it does not reach kLeast: what it has then is not worth showing.
  double seconds = 2;
  int iterations = 0;  // 0: no limit
  static constexpr int kEnough = 250, kLeast = 100;
  static constexpr double kPatience = 4;
  int turns = 0, rivers = 0;  // cards dealt an iteration, and rivers on each of them (0: the defaults)
};

struct FlopPreviewResult {
  struct Node {
    std::string id;              // as in the built tree: r:0:c:b30
    int player;
    int actions;
    std::vector<float> strategy;  // actions x NUM_COMBOS, in the tree's action order; 0 for hands not in the range
  };
  std::vector<Node> nodes;
  LineSet flop_lines;  // the flop's bets alone: the same flop decisions, with nothing after them
  int iterations = 0;
  double seconds = 0, setup_seconds = 0;
  size_t bytes = 0;
};

// Needs a three-card board and lines. Rake and ICM are not modelled. CPU only. False and err if it cannot run.
bool flop_preview(const GameConfig& cfg, const FlopPreviewOptions& opt, FlopPreviewResult& out, std::string& err);

}  // namespace pio
