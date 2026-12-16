// Shared by the host, Metal (C++) and OpenCL C, which has no enum base types or bare struct names.
#ifdef __OPENCL_VERSION__
#define WSOLVER_ENUM(name) enum name
#define WSOLVER_ANON_ENUM enum
typedef struct TraversalNode TraversalNode;
typedef struct HandPrefixes HandPrefixes;
typedef struct PrefixEntry PrefixEntry;
typedef struct BoardPrefixes BoardPrefixes;
typedef struct IterationParams IterationParams;
typedef struct RiverRound RiverRound;
typedef struct PairedRiverRound PairedRiverRound;
typedef struct TwoBetRiver TwoBetRiver;
typedef struct AllinTable AllinTable;
typedef struct AllinBatch AllinBatch;
typedef uint RiverRoundKind;  // the enum below is RiverRoundKinds: a struct member of enum type would be int
#define WSOLVER_ROUND_KIND RiverRoundKinds
#else
#define WSOLVER_ENUM(name) enum name : unsigned
#define WSOLVER_ANON_ENUM enum : unsigned
#define WSOLVER_ROUND_KIND RiverRoundKind
#endif
// Only on the river do folds share the showdown table's zeros for blocked hands.
// A single public card after the root could be a turn or a river.
WSOLVER_ENUM(NodeKind) { Decision, Deal, RiverShowdown, Fold, AllIn, RiverFold };
struct TraversalNode {
  unsigned child, count, kind, actor, storage, aux, card, deals, deal_count, reach_offset[2], value_row, child_value,
      public_cards;
  float chance_weight, win[2], loss[2], tie[2];
};
// The first card's high bit marks a hand blocked by this board. Folds still
// need the real cards for removal. Keep the whole record at 16 bytes.
WSOLVER_ANON_ENUM { blocked_card_bit = 128 };
struct HandPrefixes {
  unsigned short lo[3], hi[3];
  unsigned char card[2];
  short same;  // matching opponent index or -prefix_count (at most 54 + 3 * 1326 slots)
};
struct PrefixEntry {
  unsigned short hand, slot;
};
WSOLVER_ANON_ENUM { empty_prefix = 0, total_prefix = 1, first_card_prefix = 2, first_rank_prefix = first_card_prefix + 52 };
// Metal packs four hand/slot pairs into each uint4. On Metal start[0] is
// the padded all-hands length and start[1..52] hold offset | (length << 16).
// The discrete backends use the same records with cumulative offsets.
WSOLVER_ANON_ENUM { metal_card_batch = 4, metal_hand_batch = 32 };
struct BoardPrefixes {
  unsigned index_offset, hand_offset, start[54], prefix_count;
};
WSOLVER_ENUM(AverageMode) { DenseAverage, WeightedAverage, SkipAverage };
struct IterationParams {
  unsigned hands0, hands1, stride, p;
  float positive_discount, negative_discount, average_discount;
  unsigned accumulate, phase;
  float sample_weight;
#ifdef WSOLVER_GPU_OPTIONS
  // OpenCL and CUDA (gpu_pack.hpp): what Metal makes function constants
  unsigned sqrt_regret_weights, average_mode;
  // 0: a CFR pass; a hybrid solve's report (#582), on the average strategy (the sums passed as the
  // regrets) and writing nothing: 1 the traverser plays it too (EV), 2 a best response to it.
  unsigned mode;
#endif
  // the rough solve of prune_rare (#652): river rows' strategy sums left alone (Solver::sums_above_river), as the CPU
  // leaves them; it reads the flop's and the turn's averages only. Last, so positional initializers leave it 0.
  unsigned river_sums_off;
};

WSOLVER_ENUM(WSOLVER_ROUND_KIND) { BetBothSides, FinalRaise, BetWithRaise, BetThenCheck };
struct RiverRound {
  unsigned root, board, storage[4];
  RiverRoundKind kind;
  float win[3][2], loss[3][2], tie[3][2], fold[2][2];
};

struct PairedRiverRound {
  unsigned root;
  RiverRound branches[2];
};

struct TwoBetRiver {
  unsigned root, board, storage[4], has_big_bet;
  float win[4][2], loss[4][2], tie[4][2], fold[4][2];
};

struct AllinTable {
  unsigned word_offset, bytes_per_count;
  float scale;
};

// Metal uses four SIMD groups per 128-thread group. Each also processes several hands.
WSOLVER_ANON_ENUM { metal_allin_hands = 4, metal_allin_group_hands = 4 * metal_allin_hands };

struct AllinBatch {
  unsigned table, count, value_offset[4], reach_offset[2][4];
  float win_minus_loss[2][4], loss[2][4];
};
