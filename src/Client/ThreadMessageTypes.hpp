#pragma once
#include "spsc_queue.hpp"
#include <cstddef>
#include <cstdint>
#include <ev++.h>
#include <array>
#include <optional>
#include <span>
#include <vector>
#include "Constants.hpp"

// For interacting with peer manager

template<class T, std::size_t N>
struct beamable_spsc_t {
  spsc_queue<T, N> queue;
  ev::async consumer;
};

// n_addr   : Network Ordered Address
// n_port   : Network Ordered Port
// is_v6    : is ipv6 ?
// peer_id  : optional.
struct peer_contact {

  std::array<std::byte, 16> n_addr{};
  std::uint16_t n_port{};
  bool is_v6{};
  std::optional<std::array<std::byte, 20>> peer_id;

  inline bool operator == (const peer_contact& other) const {
    return ( is_v6 == other.is_v6 && n_addr  == other.n_addr && n_port == other.n_port );
  }

};

// For interacting with file_manager

using hash_t = std::array<std::byte, 20>;

struct hash_wrt_request_t {

  // piece: actual piece identifier
  // buffer: completed byte buffer of actual piece data
  // parole: if piece is a failed retried piece that should return hashes of individual blocks
  //         to help isolate bad peers;

  std::uint32_t              piece;
  std::span<const std::byte> buffer;
  bool                       parole;

};

enum class hash_wrt_status {
  passed,
  hash_mismatch,
  io_failure
};

struct hash_wrt_response_t {

  std::uint32_t       piece;
  bool                status;
  std::vector<hash_t> block_hashes;

};

using hash_reqt_channel_t = beamable_spsc_t<hash_wrt_request_t, bprotocol::constants::piece_channels_limit>;

using hash_resp_channel_t = beamable_spsc_t<hash_wrt_response_t, bprotocol::constants::piece_channels_limit>;
