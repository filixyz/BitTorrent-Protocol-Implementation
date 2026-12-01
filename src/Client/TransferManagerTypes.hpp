#ifndef TRNSFR_TYPES
#define TRNSFR_TYPES

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <numbers>
#include <optional>
#include <ranges>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <cstddef>
#include "DynamicBitset.hpp"
#include <chrono>
#include "Constants.hpp"

struct piece_request_t {

  std::uint32_t piece_index;
  std::uint32_t block_index;

  // arrival time is caluclated transiently at call site.
  // the difference of the request time from that is that pieces RTT
  //
  std::chrono::time_point<std::chrono::steady_clock> request_time;

  explicit piece_request_t (std::uint32_t p, std::uint32_t b): piece_index(p), block_index(b) {}


};

class block_requests_list_t {

  static_assert(sizeof(piece_request_t) == 16 and  std::is_trivially_copyable_v<piece_request_t>);

  std::size_t sent_count {0};
  std::vector<piece_request_t> request_list;

public:

  using rtt_duration = std::chrono::microseconds;

  block_requests_list_t() { request_list.reserve(bprotocol::constants::max_block_limit() / 4); }

  bool push_block_request ( std::uint32_t piece, std::uint32_t block ) {

    if ( request_list.size() >= bprotocol::constants::max_block_limit() ) return false;

    request_list.emplace_back(piece, block);

    return true;

  }

  bool unsent_requests_exist() const {

    return (request_list.size() > sent_count);

  }

  // Safe Usage:
  // while (unsent_requests_exist()) {
  //    auto request = get_head_request();
  //    // dispatch or do whatever here
  // }
  //
  // if get_head_request() is invoked and non exists, or
  // inner vector is empty accessing returned reference is UB.
  //
  piece_request_t get_head_request() const {

    assert(unsent_requests_exist());

    return request_list[sent_count];

  }

  void mark_head_sent() {

    assert(unsent_requests_exist());

    request_list[sent_count].request_time = std::chrono::steady_clock::now();

    ++sent_count;

  }

  // This function removes the just recived block from the peers request list
  // and returns the rtt the block experienced on link, if not found return is nullopted
  //
  [[nodiscard]] std::optional<rtt_duration> pop_recieved_block (std::uint32_t piece, std::uint32_t block) {

    auto start = request_list.begin();
    auto last  = std::next(start, sent_count);

    auto found = std::find_if (start, last, [&](const piece_request_t& request){
      return
        request.piece_index == piece && request.block_index == block;
    });

    if (found == last) return std::nullopt; // not found.

    rtt_duration rtt = std::chrono::duration_cast<rtt_duration> (
        std::chrono::steady_clock::now() - (*found).request_time
    );

    request_list.erase(found);

    --sent_count;

    return rtt;

  }

};

struct block_slot_t {

};

struct peer_stat_t {
  bool seeding {false};
  bool interesting {false};
};

enum class piece_state_t: std::uint8_t {
  completed,
  hashing,
  inflight,
  free
};

enum class block_state_t: std::uint8_t {
  requested,
  unrequested,
  recieved,
};


struct piece_downloading_t {
  std::size_t piece;
  std::vector<block_state_t> block_map {block_state_t::unrequested};
  block_slot_t piece_storage;
};

namespace rank_partitions {

  static constexpr std::size_t static_count           {2};
  static constexpr std::size_t inflights              {0};
  static constexpr std::size_t seed_space_index       {1};

};

struct piece_t {

  std::size_t    references{0};
  std::size_t    rank_index{0};
  piece_state_t  state {piece_state_t::free};

};

struct piece_manager_t {

  DynamicBitset                         downloaded_pieces;
  std::vector<piece_t>                  piece_map;
  std::vector<std::size_t>              ranked_pieces;
  std::vector<std::size_t>              rank_partition;
  std::unordered_map
    <std::size_t, piece_downloading_t>  downloading_pieces;


  bool paritition_exists(std::size_t current_index) {

    return (current_index + 1) < rank_partition.size();

  }

  // if parition does not exist and one proceeds to check if it has pieces
  // thats UB fam, correct usage: check parition_exists(piece) first
  // and then use that knowledge to shoot yourself in the foot if you want
  //
  bool partition_has_pieces(std::size_t current_index) {

    return rank_partition[current_index + 1] - rank_partition[current_index];

  }

  static std::size_t derive_rank(std::size_t references) {

    // Since peer ranks are determeined by thier peer count and
    // inflights and seed spaces already occupy the first two indexes
    // of the peratition table index 0, and 1 respectively, and recall that we
    // don't add ranks for seeders pieces, so a piece with a single leeching peer
    // that pieces rank should be situated after the seeds space index which is
    // 1 + pieces peer count AKA that pieces rank

    return references + rank_partitions::seed_space_index;

  }

  void increase_piece_rank(std::size_t piece_index) {

    auto& piece = piece_map[piece_index];

    piece.references++;

    if ( piece.state != piece_state_t::free ) return;

    const std::size_t new_rank = derive_rank(piece.references); // increase peer_count then return new rank

    // The switching piece here is the last piece in the peers old rank (before peer count increase)
    //
    auto& switching_piece = piece_map[ ranked_pieces [ rank_partition[new_rank] - 1 ] ];

    std::swap( ranked_pieces[piece.rank_index], ranked_pieces[switching_piece.rank_index] );

    std::swap( piece.rank_index, switching_piece.rank_index);

    if (!paritition_exists(new_rank)) rank_partition.push_back( piece_count() );

    rank_partition[new_rank] = piece.rank_index;

  }

  void decrease_piece_rank(std::size_t piece_index) {

    auto& piece = piece_map[piece_index];

    assert(piece.references > 0);

    const std::size_t old_reference_count = piece.references--;

    if ( piece.state != piece_state_t::free ) return;

    const std::size_t old_rank = derive_rank(old_reference_count);

    // The switching piece here is the first piece in the pieces old rank (before peer count reduction)
    //
    auto& switching_piece = piece_map[ ranked_pieces[rank_partition[old_rank]] ];

    std::swap( ranked_pieces[piece.rank_index], ranked_pieces[switching_piece.rank_index] );

    std::swap( piece.rank_index, switching_piece.rank_index );

    rank_partition[old_rank] += 1;

  }

  void inflight_rank_move(std::size_t piece);
  void dormant_rank_move(std::size_t piece);
  void default_rank_move(std::size_t piece);


public:

  piece_manager_t(std::size_t piece_count)
    : downloaded_pieces(piece_count), piece_map(piece_count), ranked_pieces(piece_count), rank_partition( rank_partitions::static_count )
  {

    for (std::size_t index : std::views::iota(std::size_t{0}, piece_count)) {
      piece_map[index].rank_index = index;
      ranked_pieces[index] = index;
    }

    rank_partition.push_back(piece_count);

  }

  std::size_t piece_count() const {

    return piece_map.size();

  }

  std::optional<peer_stat_t> on_piece_have(std::size_t piece, DynamicBitset& bitfield) {

    bool bit_was_set = bitfield.set(piece);

    if ( !bit_was_set ) return std::nullopt;

    peer_stat_t peer {};

    if ( bitfield.all() ) { /* this guy just became a seeder */

      for (auto p : std::views::iota(std::size_t(0), piece_count())) {

        if ( p == piece ) continue;

        decrease_piece_rank(p);

      }

      peer.seeding = true;

    } else {

      increase_piece_rank(piece);

    }

    if ( !downloaded_pieces.test(piece) ) peer.interesting = true;

    return peer;

  }

  peer_stat_t on_new_bitfield (DynamicBitset& bitfield) {

    // function has some internal redundancies but it looks really beautiful
    // so fuck the performance gains of manual iterations and testing

    peer_stat_t peer;

    if ( bitfield.has_bits_not_in(downloaded_pieces) ) peer.interesting = true;

    if ( bitfield.all()) peer.seeding = true;

    else for ( auto piece : bitfield.set_bits() ) increase_piece_rank(piece);

    return peer;

  }

  void on_leaving_bitfield(DynamicBitset& bitfield) {

    if (bitfield.all()) return;

    for ( auto piece : bitfield.set_bits() ) decrease_piece_rank(piece);

  }


  void assign_blocks();
  void reclaim_assigned_blocks();

  void block_completion_notification(std::size_t piece, std::size_t block_index);

};

#endif
