#ifndef TRNSFR_TYPES
#define TRNSFR_TYPES

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <cstddef>
#include <chrono>
#include "Constants.hpp"
#include "DynamicBitset.hpp"
#include "utils.hpp"
#include "spsc_queue.hpp"
#include "ThreadMessageTypes.hpp"

namespace piece {

struct peer_ref {

  void* peer {nullptr};
  std::size_t cached_generation {0};

  bool operator==(const peer_ref& other) const { return peer == other.peer and cached_generation == other.cached_generation; }

};

struct request_t {

  std::uint32_t piece_index;
  std::uint32_t block_index;

  // arrival time is caluclated transiently at call site.
  // the difference of the request time from that is that pieces RTT
  //
  std::chrono::time_point<std::chrono::steady_clock> request_time;

  explicit request_t (std::uint32_t p, std::uint32_t b): piece_index(p), block_index(b) {}


};

struct manager_t;

using rtt_duration = std::chrono::microseconds;

class requests_list_t {

  static_assert(sizeof(request_t) == 16 and  std::is_trivially_copyable_v<request_t>);

  friend manager_t;

  std::size_t sent_count {0};
  std::vector<request_t> request_list;

  void reset() {

    request_list.clear();  sent_count = 0;

  }

public:

  requests_list_t() { request_list.reserve(bprotocol::constants::max_block_limit() / 4); }

  bool has_capacity() const {

    return request_list.size() < bprotocol::constants::max_block_limit();

  }

  bool push_block_request ( std::uint32_t piece, std::uint32_t block ) {

    if ( !has_capacity() ) return false;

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
  //    mark_head_sent();
  // }
  //
  // if get_head_request() is invoked and non exists, or
  // inner vector is empty accessing returned reference is UB.
  //
  request_t get_head_request() const {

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
  [[nodiscard]] std::optional<rtt_duration> pop_received_block (std::uint32_t piece, std::uint32_t block) {

    auto start = request_list.begin();
    auto last  = std::next(start, sent_count);

    auto found = std::find_if (start, last, [&](const request_t& request){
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

struct storage_key_t {

  std::size_t   key {};
  std::uint32_t cached_gen {};

};

struct assembler {

  static std::size_t slot_count ( std::uint64_t piece_length ) {

    return bprotocol::constants::max_assembler_allocation_budget_in_bytes / piece_length;

  }

  std::span<std::byte> get_slot (std::size_t slot) {

    assert( slot < slot_count(piece_length) );

    auto start_byte = slot * piece_length;

    std::byte* ptr = slab.get() + start_byte;

    return { ptr, piece_length };

  }

  std::unique_ptr<std::byte[]>  slab          { nullptr };
  std::vector<std::uint32_t>    generations   {};
  std::vector<std::size_t>      freelist      {};
  const std::uint32_t           piece_length  {};
  hash_reqt_channel_t&          hash_channel;
  DynamicBitset                 reserved;

  static std::size_t invariant_asserting_slot_count(std::size_t piece_length_) {

    assert(
      piece_length_ != 0 &&
      piece_length_ <= bprotocol::constants::max_assembler_allocation_budget_in_bytes  &&      // at leas one slot
      slot_count(piece_length_) <= bprotocol::constants::piece_channels_limit                  // fits the channel
    );

    return slot_count(piece_length_);

  }

  assembler (std::uint32_t piece_length_, hash_reqt_channel_t& channel)

    : piece_length(piece_length_), hash_channel(channel), reserved(invariant_asserting_slot_count(piece_length))

  {

    slab = std::make_unique_for_overwrite<std::byte[]>( bprotocol::constants::max_assembler_allocation_budget_in_bytes );

    const std::size_t slots = slot_count(piece_length);

    generations.resize( slots, std::uint32_t{0} );

    freelist.reserve( slots );

    for (std::size_t slot{0}; slot < slots; ++slot ) freelist.push_back(slot);

  }

  std::optional<storage_key_t> acquire() {

    if (freelist.empty()) return std::nullopt;

    auto slot_id = freelist.back();

    storage_key_t slot  { slot_id, generations[ slot_id ] };

    reserved.set( slot_id );

    freelist.pop_back();

    return slot;

  }

  void release(const storage_key_t& slot) {

    assert(slot.cached_gen == generations[slot.key]);

    assert( reserved.test(slot.key) );

    ++generations[slot.key];

    freelist.push_back(slot.key);

    reserved.reset(slot.key);

  }

  void write_block(const storage_key_t& slot, std::size_t block, std::span<const std::byte> raw_data) {

    assert(slot.cached_gen == generations[slot.key]);

    assert( raw_data.size_bytes() <= bprotocol::constants::block_size );

    assert( reserved.test(slot.key) );

    auto start_byte = block * bprotocol::constants::block_size;

    assert( start_byte + raw_data.size_bytes() <= piece_length);

    auto raw_block = get_slot(slot.key).subspan(start_byte, raw_data.size_bytes());

    std::ranges::copy(raw_data, raw_block.begin());


  }

  void dispatch_hash(const storage_key_t& slot, std::uint32_t piece, std::uint32_t length, bool parole) {

    assert(slot.cached_gen == generations[slot.key]);

    assert( reserved.test(slot.key) );

    assert(length <= piece_length);

    auto raw_piece = get_slot(slot.key).subspan(0, length);

    hash_wrt_request_t new_request { piece, raw_piece, parole };

    [[maybe_unused]] auto pushed = hash_channel.queue.push(new_request);

    assert(pushed);

    hash_channel.consumer.send();

  }

};

struct peer_status_t {
  bool seeding {false};
  bool interesting {false};
};

enum class piece_state_t: std::uint8_t {
  completed,
  hashing,
  inflight,
  missing,
  parole
};

enum class block_state_t: std::uint8_t {
  unrequested,
  requested,
  received,
};

namespace rank_partitions {

  static constexpr std::size_t static_count           {1};
  static constexpr std::size_t seed_space_index       {0};

  // I could add other ranks like a high priority piece rank
  // but fuck that

};

struct piece_t {

  std::size_t    availability{0};
  std::size_t    rank_pos{0};
  piece_state_t  state {piece_state_t::missing};
  bool           parole_mode {false};

};

struct parole_piece {

  std::size_t piece;
  std::optional<peer_ref> delegate;

};

using blame_map_t = std::vector<peer_ref>;

struct download_t {

  std::vector<block_state_t> block_map {};
  blame_map_t                blame_map {};
  storage_key_t              storage;

  // if block count exceeds 65,535 ( 1GiB at 16KiB per block) counters wraparound, corrupts invariants
  // and leads to some nasty shit, my implementation though will rejects torrent
  // that have piece lengths above 16MiB which is at most 1024 blocks so things should
  // be fine.
  //
  std::uint16_t              reqsd_blocks  {0};
  std::uint16_t              recvd_blocks  {0};

  download_t( std::size_t block_count, storage_key_t storage_ )
  : block_map(block_count, block_state_t::unrequested), blame_map(block_count), storage(std::move(storage_))
  {}

};

using downloads_t = std::unordered_map<std::size_t, download_t>;


struct manager_t {

  DynamicBitset             local_bitfield;
  std::vector<piece_t>      pieces;

  std::vector<std::size_t>  rank_order;
  std::vector<std::size_t>  rank_heads;

  std::vector<std::size_t>  inflight_pieces;
  std::vector<parole_piece> parole_pieces; // These are for pieces to be retried

  downloads_t               downloading;

  const std::size_t         piece_length;
  const std::size_t         total_length;

  assembler&                pool;

  std::minstd_rand gen { std::random_device{}() };

  manager_t(std::size_t piece_count, std::size_t piece_length_, std::size_t file_size, assembler& pool_)
    : local_bitfield(piece_count), pieces(piece_count), rank_order(piece_count), rank_heads( rank_partitions::static_count )
    , piece_length(piece_length_), total_length(file_size), pool(pool_)
  {

    for (std::size_t index : std::views::iota(std::size_t{0}, piece_count)) {
      pieces[index].rank_pos = index;
      rank_order[index] = index;
    }

    rank_heads.push_back(piece_count);

  }

  std::size_t length_of(std::size_t piece) const {

    return (piece < pieces.size() - 1) ? piece_length : total_length - (piece * piece_length);

  }

  std::size_t blocks_in(std::size_t piece) const {

    return utils::ceil_div( length_of(piece) , bprotocol::constants::block_size );

  }

  std::size_t block_byte_start(std::size_t offset) const {

    return offset * bprotocol::constants::block_size;

  }

  std::size_t block_byte_len(std::size_t piece, std::size_t offset) const {

    const std::size_t block_start = block_byte_start(offset);

    const std::size_t piece_len = length_of(piece);

    assert (block_start < piece_len);

    return std::min( bprotocol::constants::block_size, piece_len - block_start );

  }

  bool partition_exists(std::size_t current_index) {

    return (current_index + 1) < rank_heads.size();

  }

  // if parition does not exist and one proceeds to check if it has pieces
  // thats UB fam, correct usage: check partition_exists(piece) first
  // and then use that knowledge to shoot yourself in the foot if you want
  //
  std::size_t partition_size(std::size_t current_index) const {

    return rank_heads[current_index + 1] - rank_heads[current_index];

  }

  constexpr static std::size_t partition_of(std::size_t availability) {

    // Since peer ranks are determeined by thier peer count and
    // inflights and seed spaces already occupy the first two indexes
    // of the peratition table index 0, and 1 respectively, and recall that we
    // don't add ranks for seeders pieces, so a piece with a single leeching peer
    // that pieces rank should be situated after the seeds space index which is
    // 1 + pieces peer count AKA that pieces rank

    return availability + rank_partitions::seed_space_index;

  }

  void add_availability(std::size_t piece_index) {

    auto& piece = pieces[piece_index];

    piece.availability++;

    if ( piece.state != piece_state_t::missing ) return;

    const std::size_t new_rank = partition_of(piece.availability); // increase peer_count then return new rank

    // The switching piece here is the last piece in the peers old rank (before peer count increase)
    //
    auto& switching_piece = pieces[ rank_order [ rank_heads[new_rank] - 1 ] ];

    std::swap( rank_order[piece.rank_pos], rank_order[switching_piece.rank_pos] );

    std::swap( piece.rank_pos, switching_piece.rank_pos);

    if (!partition_exists(new_rank)) rank_heads.push_back( piece_count() );

    rank_heads[new_rank] = piece.rank_pos;

  }

  void remove_availability(std::size_t piece_index) {

    auto& piece = pieces[piece_index];

    assert(piece.availability > 0);

    const std::size_t old_availability = piece.availability--;

    if ( piece.state != piece_state_t::missing ) return;

    const std::size_t old_rank = partition_of(old_availability);

    // The switching piece here is the first piece in the pieces old rank (before peer count reduction)
    //
    auto& switching_piece = pieces[ rank_order[rank_heads[old_rank]] ];

    std::swap( rank_order[piece.rank_pos], rank_order[switching_piece.rank_pos] );

    std::swap( piece.rank_pos, switching_piece.rank_pos );

    rank_heads[old_rank] += 1;

  }

  void take_piece(std::size_t piece_index) {

    auto& piece = pieces[piece_index];

    assert(piece.rank_pos >= rank_heads[rank_partitions::seed_space_index]);

    assert(piece.state == piece_state_t::missing);

    const auto actual_availability = piece.availability;

    while ( partition_of(piece.availability) != rank_partitions::seed_space_index ) remove_availability(piece_index);

    auto& seed_space_first_piece = pieces[ rank_order[ rank_heads[rank_partitions::seed_space_index] ] ];

    std::swap(rank_order[piece.rank_pos], rank_order[seed_space_first_piece.rank_pos]);

    std::swap(piece.rank_pos, seed_space_first_piece.rank_pos);

    rank_heads[rank_partitions::seed_space_index] += 1;

    piece.availability = actual_availability;

    piece.state = piece_state_t::inflight;

  }

  void release_piece(std::size_t piece_index) {

    auto& piece = pieces[piece_index];

    assert(piece.rank_pos < rank_heads[rank_partitions::seed_space_index]);

    assert(piece.state != piece_state_t::missing);

    const std::size_t selected_last_piece_index = rank_heads[rank_partitions::seed_space_index] - 1;

    auto& selected_last_piece = pieces[rank_order[selected_last_piece_index]];

    std::swap(rank_order[piece.rank_pos], rank_order[selected_last_piece.rank_pos]);

    std::swap(piece.rank_pos, selected_last_piece.rank_pos);

    rank_heads[rank_partitions::seed_space_index] = selected_last_piece_index;

    const auto actual_availability = piece.availability;

    piece.availability = 0;

    piece.state = piece_state_t::missing;

    while ( partition_of(piece.availability) != partition_of(actual_availability) ) add_availability(piece_index);

  }


  // These are skeleton implementations mostly concerned with happy paths

  void track_download(std::size_t piece, storage_key_t& storage) {

    auto [it, inserted] = downloading.try_emplace( piece, blocks_in(piece), std::move(storage) );

    assert(inserted);

  }

  [[nodiscard]] storage_key_t untrack_download(std::size_t piece) {

    storage_key_t storage = std::move(downloading.at(piece).storage);

    downloading.erase(piece);

    return storage;

  }

  // begin download shpuld only be called on missing pieces that has not been taken
  // for parole pieces: the caller must be sure the piece has not delagate, then try to being
  // the download if it suceeeds (a storage key is available), then set the delegate
  // a parole piece with a delegate means said piece is downloading from said delegate
  // a parole piece with no delegate means no one has been delgated an an ideal peer can take up the
  // task. all in all for parole pieces delegate assignemnet and download beginning must be an atomic
  // operation.
  //
  bool begin_download(std::size_t piece) {

    auto& piece_obj = pieces[piece];

    assert(piece_obj.state == piece_state_t::missing or piece_obj.state == piece_state_t::parole);

    auto storage = pool.acquire();

    if (!storage) return false;

    if ( piece_obj.state == piece_state_t::missing ) /* I dont know if checking if !piece.parole_mode is a better check */ {

      take_piece(piece);

      inflight_pieces.push_back(piece);

    }

    // if piece is not missing the piece must always be a piece in parole mode but download tracker
    // for you to be here as a parole piece it means there must be a delegate

    track_download(piece, storage.value());

    piece_obj.state = piece_state_t::inflight;

    return true;
  }

  bool begin_parole_download(parole_piece& ppiece, peer_ref delegate) {

    auto& piece_obj = pieces[ppiece.piece];

    assert(piece_obj.parole_mode == true and piece_obj.state == piece_state_t::parole);

    bool storage_secured = begin_download(ppiece.piece);

    if (!storage_secured) return false;

    ppiece.delegate = delegate;

    return true;

  }

  void begin_hashing(std::size_t piece) {

    auto& piece_obj = pieces[piece];

    if (!piece_obj.parole_mode) std::erase(inflight_pieces, piece);

    piece_obj.state = piece_state_t::hashing;

    auto& storage = downloading.at(piece).storage;

    pool.dispatch_hash(storage, piece, length_of(piece), piece_obj.parole_mode);

  }

  void piece_completed(std::size_t piece) {

    auto& piece_obj = pieces[piece];

    piece_obj.state = piece_state_t::completed;

    if (piece_obj.parole_mode) {

      auto found = std::find_if(parole_pieces.begin(), parole_pieces.end(), [&](const parole_piece& p) { return p.piece == piece; });

      parole_pieces.erase(found);

      piece_obj.parole_mode = false;

    }

    auto storage = untrack_download(piece);

    pool.release(storage);

    local_bitfield.set(piece);

  }

  void abort_download(std::size_t piece) {

    auto& piece_obj = pieces[piece];

    if (piece_obj.parole_mode) {

      auto found = std::find_if(parole_pieces.begin(), parole_pieces.end(), [&](const parole_piece& p) { return p.piece == piece; });

      (*found).delegate.reset();

      piece_obj.state = piece_state_t::parole;

    } else {

      std::erase(inflight_pieces, piece);

      release_piece(piece);

      piece_obj.state = piece_state_t::missing;

    }

    auto storage = untrack_download(piece);

    pool.release(storage);
  }

  // This should be called after the caller notices that the disk thread
  // rerpots that the piece hash failed so it has a list of the sha1 hash of all
  // individual blocks that make up the piece, only when this is done should this function be called
  // if this is done in the opposite direction the it can break the piece relay slot logic
  //
  blame_map_t piece_hash_failed(std::size_t piece) {

    auto& download_record = downloading.at(piece);

    auto blame_map = std::move(download_record.blame_map);

    auto storage = untrack_download(piece);

    pool.release(storage);

    if (!pieces[piece].parole_mode) {

      pieces[piece].parole_mode = true;

      parole_pieces.push_back({piece, std::nullopt});

    } else {

      auto found = std::find_if(parole_pieces.begin(), parole_pieces.end(), [&](const parole_piece& p) { return p.piece == piece; });

      assert (found != parole_pieces.end());

      (*found).delegate.reset();

    }

    pieces[piece].state = piece_state_t::parole;

    return blame_map;

    // return piece peer references data to tarnish the reputation of
    // the peers responsible for this piece, which helps for isolating
    // bad peers for eviction when the need arises

  }

  std::size_t piece_count() const {

    return pieces.size();

  }

  std::optional<peer_status_t> on_peer_have(std::size_t piece, DynamicBitset& bitfield) {

    bool bit_was_set = bitfield.set(piece);

    if ( !bit_was_set ) return std::nullopt;

    peer_status_t peer {};

    if ( bitfield.all() ) { /* this guy just became a seeder */

      for (auto p : std::views::iota(std::size_t(0), piece_count())) {

        if ( p != piece ) remove_availability(p);

      }

      peer.seeding = true;

    } else add_availability(piece);

    if ( !local_bitfield.test(piece) ) peer.interesting = true;

    return peer;

  }

  peer_status_t on_peer_bitfield ( const DynamicBitset& bitfield ) {

    // function has some internal redundancies but it looks really beautiful
    // so fuck the (extremely minuscle) performance gains of manual iterations and testing

    peer_status_t peer;

    if ( is_interesting(bitfield) ) peer.interesting = true;

    if ( bitfield.all()) peer.seeding = true;

    else for ( auto piece : bitfield.set_bits() ) add_availability(piece);

    return peer;

  }

  void on_peer_left( const DynamicBitset& bitfield ) {

    if ( bitfield.all() ) return;

    for ( auto piece : bitfield.set_bits() ) remove_availability(piece);

  }

  bool is_interesting(const DynamicBitset& bitfield) const {

    return bitfield.has_bits_not_in(local_bitfield);

  }

  std::size_t assign_blocks( const DynamicBitset& bitfield, requests_list_t& queue, const std::size_t link_limit, const peer_ref peer) {

    std::size_t total_assigned {0};

    auto pull_to_queue = [&](std::uint32_t piece) -> std::size_t {

      auto& tracker = downloading.at(piece);

      std::size_t assigned = 0;

      if (tracker.reqsd_blocks == tracker.block_map.size()) return assigned;

      auto link_capacity = link_limit - total_assigned;

      for ( std::uint32_t pos{0} ;(pos < tracker.block_map.size()) && link_capacity && queue.has_capacity(); ++pos ) {

        if (tracker.block_map[pos] != block_state_t::unrequested) continue;

        queue.push_block_request(piece, pos);

        tracker.block_map[pos] = block_state_t::requested;

        tracker.blame_map[pos] = peer;

        --link_capacity; ++assigned;

      }

      tracker.reqsd_blocks += static_cast<std::uint16_t>( assigned );

      return assigned;

    };

    auto link_queue_exhausted = [&] {

      return (total_assigned == link_limit) or !queue.has_capacity();

    };

    bool parolling {false};

    for (bool download_resources_available {true}; auto& ppiece : parole_pieces) {

      if (!ppiece.delegate && bitfield.test(ppiece.piece) && download_resources_available) {

        if ( link_queue_exhausted() ) return total_assigned;

        download_resources_available = begin_parole_download(ppiece, peer);

      }

      if ( ppiece.delegate == peer ) {

        total_assigned += pull_to_queue(ppiece.piece);

        parolling = true;

      }

      if ( link_queue_exhausted() ) return total_assigned;

    }

    if ( parolling ) return total_assigned;

    // then inflight

    for (auto piece : inflight_pieces) {

      if ( !bitfield.test(piece) ) continue;

      total_assigned += pull_to_queue(piece);

      if ( link_queue_exhausted() ) return total_assigned;

    }

    // then missing pieces to be taken for download

    auto pstv_rand_below = [&](std::size_t limit) -> std::size_t {

      // saturating sub returns 0 if subtraction woulld had lead to wraparound whether or not that is a bug
      // is for the gods to decide.
      //
      return std::uniform_int_distribution<std::size_t>{std::size_t(0), utils::saturating_sub(limit, 1)}(gen);

    };

    // This optimization is only valid if the invariant: seeders in any form (at swarm entry or transiently while in swarm)
    // does not contribute to pieces availability, only if this invariant is kept. If this does not hold bad shits can happen
    //
    std::size_t start_rank = rank_partitions::seed_space_index + (bitfield.all() ? 0 : 1);

    for ( std::size_t rank { start_rank }; partition_exists(rank); ++rank ) {

      std::size_t size = partition_size(rank);

      if (!size) continue;

      // if we are here that means torrent has not concluded and there's something we can take to download

      std::size_t unit{0};
      std::size_t start = pstv_rand_below(size);

      while ( unit < size ) {

        std::size_t piece = rank_order[  rank_heads[rank] + ( (start + unit) % size ) ];

        if ( !bitfield.test(piece) ) {  ++unit;  continue;  }

        // peer has thie piece if here is reached.

        if ( link_queue_exhausted() ) return total_assigned;

        bool storage_available = begin_download(piece);

        if ( !storage_available ) return total_assigned;

        // if we reach here that means peer still has link capacity, its queue has space for request to be pushed on
        // and the resoueces required for the download has been secured (piece storage and tracking mechanims)

        total_assigned += pull_to_queue(piece);

        if ( link_queue_exhausted() ) return total_assigned;

        // set a new rand_start, since we've successfully set a piece for download, to increase rarest first selection randomness.

        unit = 0;
        size = partition_size(rank);
        start = pstv_rand_below(size);

      }

    }

    return total_assigned;

  }

  void reclaim_blocks( requests_list_t& queue, peer_ref peer ) {

    // (1) It should be remembered that only blocks that thier request have been sent but not recieved
    // either at the transport layer (tcp) or presentation layer (unsent requests in request_list_t)
    // can be found in the queue. And a block is only ever assigned to 1 peer at a time, this those not mean
    // that two peers which might have had exlusive delagation to the same block in time, might not respond
    // with the same block.
    //
    // i am writing the context of request_list_t policy to guide me on how to reclaim blocks from it structure
    // in a fashion that ensures piece::manager_t policies are kept and enforced.
    //

    auto& list = queue.request_list;

    if (!list.empty()) { // get what needs to be reclaimed here

      std::size_t current = list.front().piece_index;

      std::uint16_t reclaims = 0;

      auto found = downloading.find(current);

      download_t* tracker = ( assert(found != downloading.end()), &(*found).second );

      for (auto& request : list) {

        if (auto& t_reqsd_blocks = (*tracker).reqsd_blocks ;request.piece_index != current) {

          ( assert(reclaims <= (t_reqsd_blocks)), t_reqsd_blocks -= reclaims);

          if ( t_reqsd_blocks == 0) abort_download(current);

          reclaims = 0;

          current = request.piece_index;

          found = downloading.find(current);

          tracker = ( assert(found != downloading.end()), &(*found).second );

        }

        auto& block = (*tracker).block_map[static_cast<std::size_t>(request.block_index)];

        auto& blame = (*tracker).blame_map[static_cast<std::size_t>(request.block_index)];

        block = ( assert(block == block_state_t::requested), block_state_t::unrequested );

        blame = ( assert(blame == peer), peer_ref{} ); // can break in endgame mode

        ++reclaims;

      }

      // abort the last piece tracker if situation dictates so, since the loop never gives it a chance to be checked

      auto& l_t_reqsd_blocks = (*tracker).reqsd_blocks;

      l_t_reqsd_blocks -= ( assert(reclaims <= (l_t_reqsd_blocks)), reclaims );

      if ( l_t_reqsd_blocks == 0 ) abort_download(current);

    }

    // Scenario: peer is a delegate of a parole piece, piece is made of 10 blocks and all 10 has been assigned the peers queue,
    // meaning tracker reqst_count is 10, 3 has been successfully responsed by the remote peer and now for some some reason
    // download needs to be aborted, requests in the queu consists of 7 requests (sent and unsent) and after going through
    // the reclaimation process of subtracting the 7 request present in queue from the pieces trackers 10 reqst_count
    // request_count stays locked permanatly at 3 and can never go lower than that since the 3 requested blocks has already been
    // satisfied aka removed from queue. parole piece is never aborted although the only piece delagted to service it is no longer
    // available if it was a normal piece it will be right not to abort since another prompting-as-ready piece can continue to supply
    // pieces from where its colleague stopped, that is why we need the peer_ref parameter to check if the peer is a delegate for a
    // parole piece we are reclaiming, which should prompt us to believe said peer is as good as dead (possibly forever) and not aborting
    // it's download specifically could lead to that piece remaining in limbo forever, hogging locked resources.
    //
    for (auto& parole : parole_pieces) {

      // we are only concerned with paroles with delegates since its only with them
      // what we stated below (and the current reclaimation situation) holds for
      //
      if (!parole.delegate) continue;

      // piece with peer as delegate needs to be aborted in an uncompleted state even if some blocks has been serviced
      // completed parole piece that are hashing should not be touched, also it should be asserted
      // that pieces in this situation cannot be missing (an unpicked normal piece), completed, nor in parole
      // the only possible  valid states for pieces that find themselves here are hashing and inflight.
      //
      auto& piece_obj = pieces[parole.piece];

      assert( piece_obj.state == piece_state_t::inflight or piece_obj.state == piece_state_t::hashing );

      if (parole.delegate == peer and piece_obj.state == piece_state_t::inflight) abort_download(parole.piece);

    }

    queue.reset(); // cleanse queue.

  }

  // peers that offer block responses that fail this check should be treated as malicious
  //
  [[nodiscard]] std::optional<std::uint32_t> get_block_key_if_valid(std::uint32_t piece, std::uint32_t block_start, std::uint32_t length) const {

    std::uint32_t block = block_start / bprotocol::constants::block_size;

    if (
      piece < piece_count()                                           && // is a valid piece
      ( block_start & (bprotocol::constants::block_size - 1) ) == 0   && // block byte start is block size aligned
      block < blocks_in(piece)                                        && // is an actual valid block
      length == block_byte_len(piece, block)                             // block length is valid expected length
    )
      return block;
    else
      return std::nullopt;

  }

  // which is the decoder, should ensure the payload size is equal to .block_byte_len(piece, block) if is not equal peer is a malicious one
  // and tthis function should not be called. The job of this function is too trust that the peer calling its being called for is of valid state
  // that way if a valid rtt is returned it means block reciept was expected ergo went as planned, if a null optional rtt was returned
  // the response by the peer is stale ergo ignored.
  //
  std::optional<rtt_duration> on_block_received(std::uint32_t piece, std::uint32_t block, std::span<const std::byte> payload, peer_ref peer, requests_list_t& queue) {

    assert( payload.size_bytes() == block_byte_len(piece, block) ); // this is to ensure that the caller keeps the invariant that
    // the peer this function is being called for is of valid state, responding with valid, correct and trusted data
    // trusted as in, we trust the payload holds the invariants it should hold, this assert is one of thos invariants

    auto rtt = queue.pop_received_block(piece, block);

    // This is a late response from a peer that has had its former delagted blocks reclaimed
    // or a peer that is for some reason responding with what was not asked.
    //
    if (!rtt) return std::nullopt;

    auto found = downloading.find(piece);

    download_t& tracker = ( assert(found != downloading.end()), (*found).second );

    assert(tracker.block_map[block] == block_state_t::requested); // this can break if endgame is implemented
    // but normally every block registered in a peers queue should have its state requested, until reclaimation
    // which pop_recieved_block will infer by returning a nulled rtt, prompting us to return early.

    assert( tracker.blame_map[block] == peer ); // can also break if endgame is imeplemented

    pool.write_block(tracker.storage, block, payload);

    tracker.block_map[block] = block_state_t::received;

    tracker.recvd_blocks++;

    if (tracker.recvd_blocks == tracker.block_map.size()) begin_hashing(piece);

    return rtt;

  }

};

}

#endif
