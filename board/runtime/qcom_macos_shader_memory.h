// SPDX-License-Identifier: MIT
// Gallivm MCJIT code pages on Darwin. LLVM's SectionMemoryManager calls
// protectMappedMemory for each finished code section before returning its
// address. Keep relocations writable and non-executable until that point.
#pragma once
#include <cerrno>
#include <sys/mman.h>
#include <unistd.h>

class QcomMacosShaderMapper final : public llvm::SectionMemoryManager::MemoryMapper {
   using Memory = llvm::sys::Memory;
   using Block = llvm::sys::MemoryBlock;
   using Purpose = llvm::SectionMemoryManager::AllocationPurpose;

public:
   Block allocateMappedMemory(Purpose purpose, size_t length, const Block *nearby,
                              unsigned flags, std::error_code &error) override {
      if (purpose != Purpose::Code)
         return Memory::allocateMappedMemory(length, nearby, flags, error);

      size_t page = static_cast<size_t>(getpagesize());
      if (!length || length > SIZE_MAX - (page - 1)) {
         error = std::make_error_code(std::errc::invalid_argument);
         return {};
      }
      size_t aligned = (length + page - 1) & ~(page - 1);
      void *address = mmap(nullptr, aligned, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
      if (address == MAP_FAILED) {
         error = std::error_code(errno, std::generic_category());
         return {};
      }
      error.clear();
      return Block(address, aligned);
   }

   std::error_code protectMappedMemory(const Block &block, unsigned flags) override {
      if ((flags & Memory::MF_WRITE) && (flags & Memory::MF_EXEC))
         return std::make_error_code(std::errc::invalid_argument);
      return Memory::protectMappedMemory(block, flags);
   }

   std::error_code releaseMappedMemory(Block &block) override {
      return Memory::releaseMappedMemory(block);
   }
};
