/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "chrome/common/ipc_message_utils.h"
#include "mozilla/ipc/SharedMemoryCursor.h"

namespace IPC {

MessageBufferWriter::MessageBufferWriter(MessageWriter* writer,
                                         uint32_t full_len)
    : writer_(writer) {
  // NOTE: We only write out the `shmem_ok` bool if we're over
  // kMessageBufferShmemThreshold to avoid bloating the size of messages with
  // small buffers.
  if (full_len > kMessageBufferShmemThreshold) {
    auto handle = mozilla::ipc::shared_memory::Create(full_len);
#if defined(MOZ_UWP) && defined(HAVE_64BIT_BUILD)
    // A valid handle does not guarantee a usable view in an app container.
    // Keep the view until serialization is done so that no later chunk needs
    // to map the section again. If mapping fails, use the inline encoding.
    if (handle.IsValid()) {
      shmem_mapping_ = handle.Map();
    }
    writer->WriteBool(static_cast<bool>(shmem_mapping_));
    if (shmem_mapping_) {
      IPC::WriteParam(writer, std::move(handle));
    } else {
      writer->NoteLargeBufferShmemFailure(full_len);
    }
#else
    bool shmem_ok = handle.IsValid();
    writer->WriteBool(shmem_ok);
    if (shmem_ok) {
      shmem_cursor_ = mozilla::MakeUnique<mozilla::ipc::shared_memory::Cursor>(
          std::move(handle));
      MOZ_ASSERT(shmem_cursor_->IsValid());
    } else {
      writer->NoteLargeBufferShmemFailure(full_len);
    }
#endif
  }
  remaining_ = full_len;
}

MessageBufferWriter::~MessageBufferWriter() {
  if (remaining_ != 0) {
    writer_->FatalError("didn't fully write message buffer");
  }

#if !defined(MOZ_UWP) || !defined(HAVE_64BIT_BUILD)
  // We couldn't write out the shared memory region until now, as the cursor
  // needs to hold on to the handle to potentially re-map sub-regions while
  // writing.
  if (shmem_cursor_) {
    IPC::WriteParam(writer_, shmem_cursor_->TakeHandle());
  }
#endif
}

bool MessageBufferWriter::WriteBytes(const void* data, uint32_t len) {
  MOZ_RELEASE_ASSERT(len == remaining_ || (len % 4) == 0,
                     "all writes except for the final write must be a multiple "
                     "of 4 bytes in length due to padding");
  if (len > remaining_) {
    writer_->FatalError("MessageBufferWriter overrun");
    return false;
  }
  remaining_ -= len;
  // If we're serializing using a shared memory region, `shmem_cursor_` will be
  // initialized.
#if defined(MOZ_UWP) && defined(HAVE_64BIT_BUILD)
  if (shmem_mapping_) {
    memcpy(shmem_mapping_.DataAs<char>() + shmem_offset_, data, len);
    shmem_offset_ += len;
    return true;
  }
#else
  if (shmem_cursor_) {
    return shmem_cursor_->Write(data, len);
  }
#endif
  return writer_->WriteBytes(data, len);
}

MessageBufferReader::MessageBufferReader(MessageReader* reader,
                                         uint32_t full_len)
    : reader_(reader) {
  // NOTE: We only write out the `shmem_ok` bool if we're over
  // kMessageBufferShmemThreshold to avoid bloating the size of messages with
  // small buffers.
  if (full_len > kMessageBufferShmemThreshold) {
    bool shmem_ok = false;
    if (!reader->ReadBool(&shmem_ok)) {
      reader->FatalError("MessageReader::ReadBool failed!");
      return;
    }
    if (shmem_ok) {
      mozilla::ipc::shared_memory::MutableHandle handle;
      if (!IPC::ReadParam(reader, &handle)) {
        reader->FatalError("failed to read shared memory handle");
        return;
      }
      if (!handle.IsValid()) {
        reader->FatalError("invalid shared memory handle");
        return;
      }
      if (handle.Size() < full_len) {
        reader->FatalError("too small shared memory handle");
        return;
      }
      shmem_cursor_ = mozilla::MakeUnique<mozilla::ipc::shared_memory::Cursor>(
          std::move(handle));
      MOZ_ASSERT(shmem_cursor_->IsValid());
    }
  }
  remaining_ = full_len;
}

MessageBufferReader::~MessageBufferReader() {
  if (remaining_ != 0) {
    reader_->FatalError("didn't fully write message buffer");
  }
}

bool MessageBufferReader::ReadBytesInto(void* data, uint32_t len) {
  MOZ_RELEASE_ASSERT(len == remaining_ || (len % 4) == 0,
                     "all reads except for the final read must be a multiple "
                     "of 4 bytes in length due to padding");
  if (len > remaining_) {
    reader_->FatalError("MessageBufferReader overrun");
    return false;
  }
  remaining_ -= len;
  // If we're serializing using a shared memory region, `shmem_cursor_` will be
  // initialized.
  if (shmem_cursor_) {
    return shmem_cursor_->Read(data, len);
  }
  return reader_->ReadBytesInto(data, len);
}

}  // namespace IPC
