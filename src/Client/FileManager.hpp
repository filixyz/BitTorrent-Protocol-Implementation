#pragma once
#include "DynamicBitset.hpp"
#include "TorrentFile.hpp"
#include "ThreadMessageTypes.hpp"
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <vector>

struct file_t {

  int                           descriptor  {not_opened};
  const std::size_t             size        {0};
  const std::filesystem::path   path;

  file_t(const std::filesystem::path _path, std::size_t _size)
    : size(_size), path(_path)  {}

  bool is_opened() const { return descriptor > not_opened; }

  void close() {
    if ( !is_opened() ) { ::close(descriptor);  descriptor = not_opened;  }
  }

  static constexpr int not_opened = -1;

  ~file_t() { if (is_opened()) close(); }

};

struct file_piece_t {
  std::size_t file;
  std::size_t offset;
  std::size_t size;
};


struct upload_piece_t {
  std::size_t index;
  std::size_t offset;
  std::vector<std::byte> block; // block.size() should be the logical size of block
};

struct file_range {
  std::size_t start_byte;
  std::size_t end_byte;
};

struct file_mapper_t {

private:

  std::filesystem::path root_directory;

public:

  std::vector<file_t> table;

  file_mapper_t(std::filesystem::path directory, TorrentFile& torrent);

  bool is_valid_name(const std::string_view name) const;

  bool preallocate(file_t&, std::error_code&);

  std::optional<std::filesystem::path> if_valid_get_path (std::span<const std::string_view> path) const;

  file_t& get_file_at(std::size_t file_idx);

  // Should only be called in piece mappers constructor will for file mapper file indexing

  void index_file(std::span<const std::string_view> path_names, std::size_t size);

};

struct piece_range_t {

  std::uint32_t inclusive_start {};
  std::uint32_t exclusive_end   {};

  bool for_empty_file () { return inclusive_start == exclusive_end; }

};

class piece_mapper_t {

  const std::size_t piece_length;
  std::vector<file_range> file_ranges;

public:

  piece_mapper_t( TorrentFile&, file_mapper_t& );
  std::vector<file_piece_t> files_for(std::size_t piece_idx) const;
  piece_range_t pieces_of (std::size_t file) const;


};

struct FileManager {

  TorrentFile&          metainfo;
  file_mapper_t         file_map;
  piece_mapper_t        piece_map;
  hash_reqt_channel_t&  request_channel;
  hash_resp_channel_t&  response_channel;

  FileManager(std::filesystem::path path, TorrentFile& torrent, hash_reqt_channel_t& reqt_channel ,hash_resp_channel_t& resp_channel)
    : metainfo(torrent), file_map(path, torrent), piece_map(torrent, file_map), request_channel(reqt_channel), response_channel(resp_channel)
  {
    create_all_empty_files();
  }

  hash_wrt_response_t handle_request( const hash_wrt_request_t&, std::error_code& );

  DynamicBitset open_existings_get_verified( std::error_code& );

  DynamicBitset normalize_recheck(std::error_code&);

private:

  void create_all_empty_files();

};
