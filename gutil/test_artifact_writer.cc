/* Copyright 2023 Google LLC

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

     http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

#include "gutil/test_artifact_writer.h"

#include <cstddef>
#include <cstdlib>
#include <filesystem>  // NOLINT: open source code
#include <fstream>
#include <ios>
#include <string>
#include <system_error>  // NOLINT: open source code
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "google/protobuf/io/zero_copy_stream_impl.h"
#include "google/protobuf/message.h"
#include "google/protobuf/text_format.h"
#include "gtest/gtest.h"
#include "gutil/proto.h"
#include "gutil/status.h"

namespace gutil {
namespace {

// Computes the Bazel artifact directory path for the currently running test,
// appending subdirectory `path` if non-empty. Does not create the directory.
absl::StatusOr<std::string> ArtifactDirectory(absl::string_view path) {
  // Pick appropriate artifact directory using Bazel environment variables, see
  // https://docs.bazel.build/versions/main/test-encyclopedia.html#initial-conditions
  char* base_dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
  if (base_dir == nullptr) {
    base_dir = std::getenv("TEST_TMPDIR");
  }
  if (base_dir == nullptr) {
    return gutil::InternalErrorBuilder()
           << "Environment variables TEST_UNDECLARED_OUTPUTS_DIR and "
              "TEST_TMPDIR undefined; is this a Bazel test run?";
  }
  std::string dir = base_dir;
  if (auto* test_info = testing::UnitTest::GetInstance()->current_test_info();
      test_info != nullptr) {
    absl::StrAppend(&dir, "/", test_info->test_case_name(), "/",
                    test_info->name());
  }
  if (!path.empty()) {
    absl::StrAppend(&dir, "/", path);
  }
  return dir;
}

// Splits a path into its directory and filename components.
std::pair<std::string_view, std::string_view> SplitPath(
    absl::string_view path) {
  size_t last_slash_pos = path.find_last_of('/');
  if (last_slash_pos == std::string::npos) {
    return std::make_pair("", path);
  }
  return std::make_pair(path.substr(0, last_slash_pos),
                        path.substr(last_slash_pos + 1));
}

}  // namespace

// -- TestArtifactWriter -------------------------------------------------------

absl::Status TestArtifactWriter::StoreTestArtifact(
    absl::string_view filename, const google::protobuf::Message& proto) {
  return StoreTestArtifact(filename, PrintTextProto(proto));
}
absl::Status TestArtifactWriter::AppendToTestArtifact(
    absl::string_view filename, const google::protobuf::Message& proto) {
  return AppendToTestArtifact(filename,
                              absl::StrCat(PrintTextProto(proto), "\n"));
}

// -- BazelTestArtifactWriter --------------------------------------------------

absl::StatusOr<std::ofstream*> BazelTestArtifactWriter::OpenOrReuseArtifactFile(
    absl::string_view path, std::ios_base::openmode mode) {
  // Check if the filename contains any subdirectories.
  auto [subdirectory, filename] = SplitPath(path);
  ASSIGN_OR_RETURN(std::string directory, ArtifactDirectory(subdirectory));

  std::string filepath = absl::StrCat(directory, "/", filename);
  // Pointer stability is preserved because `write_mutex_` is held across the
  // entire write so nothing is inserted into `open_file_by_filepath_` while the
  // returned pointer is live.
  std::ofstream& file = open_file_by_filepath_[filepath];
  if (file.is_open() && mode == std::ios_base::trunc) {
    // If we have an open file descriptor and we want to truncate the file, then
    // we close it and reopen it in truncation mode.
    file.close();
  }
  // If the file is not open, then we just want to open it in the given mode.
  if (!file.is_open()) {
    // Ensure the directory exists.
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
      return gutil::InternalErrorBuilder()
             << "failed to create test artifact directory '" << directory
             << "': " << error;
    }
    file.open(filepath, mode);
    // If the file is still not open, we have a problem.
    if (!file.is_open()) {
      return gutil::InternalErrorBuilder()
             << "unable to open test artifact file: '" << filepath << "'";
    }
  }
  return &file;
}

absl::Status BazelTestArtifactWriter::WriteToTestArtifact(
    absl::string_view path, absl::string_view contents,
    std::ios_base::openmode mode) {
  ASSIGN_OR_RETURN(std::ofstream * file, OpenOrReuseArtifactFile(path, mode));
  *file << contents;

  // We flush the contents to persist them, but leave the file open so that we
  // can continue to append to it.
  file->flush();
  if (file->good()) return absl::OkStatus();
  return gutil::InternalErrorBuilder()
         << "failed to store test artifact: '" << path << "'";
}

absl::Status BazelTestArtifactWriter::WriteProtoToTestArtifact(
    absl::string_view path, const google::protobuf::Message& proto,
    std::ios_base::openmode mode, bool append_trailing_newline) {
  ASSIGN_OR_RETURN(std::ofstream * file, OpenOrReuseArtifactFile(path, mode));
  // Scope `stream` so its destructor flushes the final buffered block before
  // writing the trailing newline or calling `file->flush()`.
  {
    google::protobuf::io::OstreamOutputStream stream(file);
    google::protobuf::TextFormat::Printer printer;
    printer.SetExpandAny(true);
    if (!printer.Print(proto, &stream)) {
      return gutil::InternalErrorBuilder()
             << "failed to print proto to test artifact: '" << path << "'";
    }
  }
  if (append_trailing_newline) *file << "\n";
  file->flush();
  if (file->good()) return absl::OkStatus();
  return gutil::InternalErrorBuilder()
         << "failed to store test artifact: '" << path << "'";
}

absl::Status BazelTestArtifactWriter::StoreTestArtifact(
    absl::string_view filename, absl::string_view contents) {
  absl::MutexLock lock(this->write_mutex_);
  return WriteToTestArtifact(filename, contents, std::ios_base::trunc);
}
absl::Status BazelTestArtifactWriter::StoreTestArtifact(
    absl::string_view filename, const google::protobuf::Message& proto) {
  absl::MutexLock lock(this->write_mutex_);
  return WriteProtoToTestArtifact(filename, proto, std::ios_base::trunc,
                                  /*append_trailing_newline=*/false);
}
absl::Status BazelTestArtifactWriter::AppendToTestArtifact(
    absl::string_view filename, absl::string_view contents) {
  absl::MutexLock lock(this->write_mutex_);
  return WriteToTestArtifact(filename, contents, std::ios_base::app);
}
absl::Status BazelTestArtifactWriter::AppendToTestArtifact(
    absl::string_view filename, const google::protobuf::Message& proto) {
  absl::MutexLock lock(this->write_mutex_);
  return WriteProtoToTestArtifact(filename, proto, std::ios_base::app,
                                  /*append_trailing_newline=*/true);
}

}  // namespace gutil
