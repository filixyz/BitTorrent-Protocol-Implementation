#include "FileManager.hpp"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <linux/limits.h>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <vector>
#include "DynamicBitset.hpp"
#include "Hasher.hpp"
#include "ThreadMessageTypes.hpp"
#include "utils.hpp"

file_mapper_t::file_mapper_t(std::filesystem::path directory, TorrentFile& torrent) {

  table.reserve(torrent.get_file_count());

  std::error_code err;
  root_directory = std::filesystem::weakly_canonical(directory, err);

  if (err) throw std::runtime_error{"Cannot resolve download directory"};

  if ( const std::string torrent_directory {torrent.get_torrent_name()}; !torrent.torrent_is_file() ) {

    if (!is_valid_name(torrent_directory)) throw std::runtime_error{"Invalid Torrent Name"};

    root_directory /= torrent_directory;

    if (std::filesystem::is_symlink(root_directory)) throw std::runtime_error{"Torrent directory is a symlink"};

  }

  std::filesystem::create_directories(root_directory);

}

void file_mapper_t::index_file(std::span<const std::string_view> path_names, std::size_t size) {

  const auto path = if_valid_get_path(path_names);

  if (!path) throw std::runtime_error{"Invalid file path from torrent"};

  table.emplace_back( path.value(), size );

}

void FileManager::create_all_empty_files() {

  for ( auto& file : file_map.table) {

    if ( std::error_code errc;  file.size == 0 ) {

      file_map.preallocate(file, errc);
      file.close();

      if ( errc ) throw std::filesystem::filesystem_error("Error preallocating:", file.path, errc);

    }
  }

}

bool file_mapper_t::is_valid_name(const std::string_view name) const {

  // very naive name validator

  if  (name.empty())                          return false;
  if  (name.length() > NAME_MAX)              return false;
  if  (name == "." or name == "..")           return false;
  if  (name.find('/')  != std::string::npos)  return false;
  if  (name.find('\\') != std::string::npos)  return false;
  if  (name.find('\0') != std::string::npos)  return false;

  return true;

}

std::optional<std::filesystem::path> file_mapper_t::if_valid_get_path (std::span<const std::string_view> path) const {

  // very naive path validator

  if (path.empty()) return std::nullopt;

  std::filesystem::path file_path = root_directory;

  for (const auto& name : path ) {

    if ( !is_valid_name(name) ) return std::nullopt;

    file_path /= name;

  }

  file_path = file_path.lexically_normal();

  std::error_code error;
  file_path = std::filesystem::weakly_canonical(file_path, error);

  if (error) return std::nullopt;

  if (file_path.string().length() >= PATH_MAX) return std::nullopt;

  auto relative_path = file_path.lexically_relative(root_directory);

  if (

    relative_path.empty()           or
    relative_path == "."            or
    *relative_path.begin() == ".."

  ) return std::nullopt;

  return file_path;

}

int open_no_interrupt(const std::filesystem::path& path , int flags, std::error_code& caught_error) {

  static_assert( file_t::not_opened == -1 );

  caught_error.clear();

  static constexpr mode_t rw_r__r__ = 0644;

  int open_response = file_t::not_opened;

  do {

    open_response = open( path.c_str(), flags , rw_r__r__ );

  } while ( open_response == file_t::not_opened && errno == EINTR);

  if ( open_response == file_t::not_opened )  caught_error.assign(errno, std::system_category() );


  return open_response;

}

int open_if_exists( const std::filesystem::path& path, std::error_code& error ) noexcept {

  static constexpr int exists_flags =  O_RDWR | O_CLOEXEC | O_NOFOLLOW;

  auto file_descriptor = open_no_interrupt( path, exists_flags, error );

  if ( error.value() == ENOENT ) error.clear();

  return file_descriptor;

}

int open_file( const std::filesystem::path& path, std::error_code& error ) noexcept {

  static constexpr int create_flags = O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW;

  auto file_descriptor = open_no_interrupt(path, create_flags, error);

  return file_descriptor;

}

void sparse_allocate_no_interrupt( const file_t& file, std::error_code& errc ) {

  errc.clear();

  int truncate_response ; do

    truncate_response = ftruncate( file.descriptor, static_cast<off_t>(file.size) );

  while ( truncate_response != 0 && errno == EINTR );

  if ( truncate_response == -1 ) {

    errc.assign(errno, std::system_category());

  }

}

ssize_t pread_no_interrupt( int source_fd, std::byte* destination, const file_piece_t& chunk, std::error_code& errc ) {

  errc.clear();

  ssize_t done {0};

  while ( static_cast<std::size_t>( done ) != chunk.size) {

    ssize_t pread_response = pread( source_fd, destination + done, chunk.size - done, static_cast<off_t>( chunk.offset + done ) );

    if ( pread_response < 0 ) {

      if (errno == EINTR) continue;

      errc.assign( errno, std::system_category() );

      break;

    }

    if (pread_response == 0) break;

    done += pread_response;

  }

  return done;

}

ssize_t pwrite_no_interrupt( int destination_fd, const std::byte* source, const file_piece_t& chunk, std::error_code& errc ) {

  errc.clear();

  ssize_t done {0};

  while ( static_cast<std::size_t>( done ) != chunk.size) {

    ssize_t pwrite_response = pwrite( destination_fd, source + done, chunk.size - done, static_cast<off_t>( chunk.offset + done ) );

    if ( pwrite_response < 0 ) {

      if (errno == EINTR) continue;

      errc.assign( errno, std::system_category() );

      break;

    }

    if (pwrite_response == 0) {

      errc = std::make_error_code( std::errc::io_error ); // THis should (ideally) never be happen

      break;

    }

    done += pwrite_response;

  }

  return done;

}

std::error_code if_truncated_normalize( file_t& file ) {

  struct stat file_stat {};

  int stat_response {}; do

    stat_response = fstat( file.descriptor, &file_stat );

  while ( stat_response < 0 and errno == EINTR );

  if ( stat_response == -1 ) return { errno, std::system_category() };

  std::error_code errc;

  if ( file_stat.st_size < static_cast<off_t>(file.size) )  sparse_allocate_no_interrupt( file, errc );

  return errc;

}

DynamicBitset FileManager::open_existings_get_verified( std::error_code& errc ) {

  errc.clear();

  DynamicBitset bitfield { metainfo.get_piece_count() };

  std::vector<std::byte> cache (metainfo.get_piece_length(), {});

  for (std::uint32_t piece {0}; piece < metainfo.get_piece_count(); ++piece) {

    std::vector<file_piece_t> files_ranges = piece_map.files_for(piece);

    ssize_t cached_bytes {0};

    for( const auto& fp : files_ranges ) {

      auto& file = file_map.get_file_at(fp.file);

      if (!file.is_opened()) file.descriptor = open_if_exists(file.path, errc);

      if (errc) return bitfield;

    }

    for ( auto prange : files_ranges ) {

      auto& file = file_map.get_file_at(prange.file);

      // if file is not opened it means file does not exists hence piece is not complete

      if ( !file.is_opened() ) break;

      ssize_t read_bytes = pread_no_interrupt( file.descriptor, &cache[cached_bytes], prange, errc );

      if ( errc ) return bitfield;

      cached_bytes += read_bytes;

      // not enough data was available in the file to read, file is shorter than expected

      if ( static_cast<std::size_t> ( read_bytes ) != prange.size ) break;

    }

    if ( const int64_t piece_size = metainfo.length_of_specific_piece(piece); cached_bytes == piece_size ) {

      std::span<const std::byte> piece_cache { cache.begin(), static_cast<std::size_t> ( piece_size ) };

      const auto apparent_hash = Hasher::get_sha1(piece_cache);

      if ( metainfo.verify_hash( piece, apparent_hash ) ) bitfield.set(piece);

    }

  }

  return bitfield;

}

DynamicBitset FileManager::normalize_recheck(std::error_code & err) {

  auto validated_pieces = open_existings_get_verified(err);

  if (err) return validated_pieces;

  for ( file_t& file : file_map.table ) {

    if ( !file.is_opened() ) continue;

    err = if_truncated_normalize(file);

    if (err) return validated_pieces;

  }

  return validated_pieces;

}


bool file_mapper_t::preallocate(file_t& file, std::error_code& errc) {

  errc.clear();

  assert( !file.is_opened() );

  std::filesystem::create_directories( file.path.parent_path(), errc );

  if (errc) return false;

  // allocate here.

  file.descriptor = open_file(file.path, errc);

  if ( errc ) return false;

  errc = if_truncated_normalize(file);

  if (errc) return false;

  return true;

}

piece_mapper_t::piece_mapper_t(TorrentFile& torrent, file_mapper_t& file_mapper)
  : piece_length(torrent.get_piece_length()) , file_ranges(torrent.get_file_count())
{

  if (torrent.torrent_is_file()) {

    file_ranges[0] = { 0, static_cast<std::size_t>( torrent.get_download_size() ) };

    const auto name = torrent.get_torrent_name();

    file_mapper.index_file(std::span{&name, 1}, torrent.get_download_size());

    return;

  }

  const auto& files = torrent.files().value().get();

  std::size_t start_byte = 0;

  for (std::size_t file_index = 0; const auto& file : files) {

    const auto& file_map =
      file
      .get_as<ben::decoded_type::dictionary>();

    const std::size_t file_size =
      (*file_map.find("length"))
      .second
      .get_as<ben::decoded_type::integer>();

    file_ranges[file_index] =  {start_byte, file_size + start_byte};

    const auto& path_list =
      (*file_map.find("path"))
      .second
      .get_as<ben::decoded_type::list>();

    std::vector<std::string_view> decoded_path_list;

    for (const auto& path : path_list) {

      if (path.type() != ben::encode_type::string) throw std::runtime_error{" torrent path list names not string "};

      decoded_path_list.push_back(path.get_as<ben::decoded_type::string>());

    }

    file_mapper.index_file( decoded_path_list, file_size );

    start_byte += file_size;

    ++file_index;
  }

}

piece_range_t piece_mapper_t::pieces_of ( std::size_t file_index ) const {

  assert ( file_index < file_ranges.size() );

  const file_range& file = file_ranges[file_index];

  if ( file.end_byte == file.start_byte ) return { 0, 0 };

  return {

    .inclusive_start  = static_cast<std::uint32_t> ( file.start_byte / piece_length ) ,
    .exclusive_end    = static_cast<std::uint32_t> ( utils::ceil_div(file.end_byte, piece_length) )

  };

}

std::vector<file_piece_t> piece_mapper_t::files_for(std::size_t piece_index) const {

  static constexpr auto comparator = [](const file_range& a, std::size_t b){ return a.end_byte < b; };

  const std::size_t piece_byte_mark = piece_index * piece_length;

  auto found = std::lower_bound(file_ranges.begin(), file_ranges.end(), piece_byte_mark, comparator);

  std::size_t file_idx = found - file_ranges.begin();

  std::vector<file_piece_t> files;

  std::size_t piece_remaining = piece_length;

  for (; file_idx < file_ranges.size() && piece_remaining != 0; ++file_idx) {

    const auto& file_map  = file_ranges[file_idx];

    std::size_t file_start = 0;
    std::size_t available_in_file = file_map.end_byte - file_map.start_byte;

    // skip ghost files with file sizes equal to zero
    // and files where the piece byte mark is exactly where the current file
    // ended meaning this piece contributes nothing to it.

    if (!available_in_file or piece_byte_mark == file_map.end_byte) continue;

    if ( piece_byte_mark > file_map.start_byte ) {
      file_start = piece_byte_mark - file_map.start_byte;
      available_in_file = file_map.end_byte - piece_byte_mark;
    }

    std::size_t writable = std::min( available_in_file, piece_remaining );

    files.push_back({ file_idx, file_start, writable });

    piece_remaining -= writable;

  }

  return files;
}

file_t& file_mapper_t::get_file_at(std::size_t file_idx) {

  assert(file_idx < table.size());

  return table[file_idx];

}


hash_wrt_response_t FileManager::handle_request( const hash_wrt_request_t& request , std::error_code& error) {

  error.clear();

  hash_wrt_response_t response {};

  response.piece = request.piece;

  assert (request.buffer.size_bytes() == static_cast<size_t> ( metainfo.length_of_specific_piece(request.piece)) );

  const auto apparent_hash = Hasher::get_sha1( request.buffer );

  if ( metainfo.verify_hash( request.piece, apparent_hash ) ) {

    const auto piece_chunks = piece_map.files_for(request.piece);

    std::size_t current_offset = 0;

    for ( const auto& chunk : piece_chunks ) {

      file_t& owner_file = file_map.get_file_at(chunk.file);

      if ( !owner_file.is_opened() ) {

        file_map.preallocate(owner_file, error);

        if ( error ) break;

        assert(owner_file.is_opened());

      }

      const std::byte* read_address = request.buffer.data() + current_offset;

      ssize_t written = pwrite_no_interrupt( owner_file.descriptor, read_address, chunk, error );

      if (error) break;

      assert( static_cast<std::size_t>(written) == chunk.size );

      current_offset += written;

    }

    if  (!error)  response.status = hash_wrt_status::passed;
    else          response.status = hash_wrt_status::io_failure;

  } else {

    response.status = hash_wrt_status::hash_mismatch;

  }

  if ( error ) return response;

  if (
    (  request.parole and response.status == hash_wrt_status::passed  )
                                  or
    ( !request.parole and response.status == hash_wrt_status::hash_mismatch )
  ) {

    const std::size_t block_count = metainfo.blocks_in(request.piece);

    for ( std::size_t block {0}; block < block_count; ++block) {

      std::span<const std::byte> raw_block = request.buffer.subspan(
        metainfo.block_byte_start(block), metainfo.block_byte_len(request.piece, block)
      );

      response.block_hashes.push_back( Hasher::get_sha1(raw_block) );

    }

  }

  return response;

}
