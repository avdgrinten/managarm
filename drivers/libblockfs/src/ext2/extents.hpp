#pragma once

#include "ext2fs.hpp"

namespace blockfs::ext2fs {

struct ExtentWalkInfo {
	ExtentHeader *hdr;
	// null for the inode embedded level
	std::optional<uint64_t> block;
	uint16_t index;

	// for non-leaf levels
	ExtentIndex *indices;
	// for leaf level
	Extent *extents;
};

enum class ExtentIterDecision {
	keepGoing,
	stop
};

struct ExtentWalker {
	ExtentWalker(FileSystem *fs, Inode *inode, bool lookup) : fs{fs}, inode{inode}, lookup{lookup} { }

	static constexpr uint16_t maxExtentDepthAfterInode = 4;

	/*
	 * blockIndex: The block index within the file to be searched/inserted in/to the extent tree.
	 * Enter: A callback accepting `const ExtentWalkInfo &` that is called before a new tree level is entered.
	 * Leave: A callback accepting `const ExtentWalkInfo &` that is called at the end going up the walked levels.
	 *
	 * If looking up a block returns a boolean indicating whether the block was found.
	 *
	 * Callers must hold inode->blockMapMutex.
	 */
	template<typename Enter, typename Leave>
	async::result<bool> walk(uint64_t blockIndex, Enter enter, Leave leave) {
		auto hdr = &inode->diskInode()->data.extents.hdr;
		std::optional<uint64_t> currentBlock;

		ExtentWalkInfo path[5];
		// Cache windows backing the on-disk nodes in path: windows[k] backs path[k].
		// The inode-embedded root (path[0]) has no backing window.
		MetadataCache::BlockWindow windows[5];
		int pathCount = 0;

		while(hdr->depth != 0) {
			assert(hdr->magic == EXT4_EXTENT_MAGIC);

			auto indices = hdr->indices();

			uint32_t prevIndex = 0;

			assert(hdr->entries);

			for(uint32_t i = 0; i < hdr->entries; i++) {
				auto &idx = indices[i];
				if(idx.block > blockIndex) {
					break;
				}

				prevIndex = i;
			}

			if(lookup) {
				if(indices[prevIndex].block > blockIndex)
					co_return false;
			}

			// There should be at most 3 intermediate levels in a valid ext4 extent tree.
			assert(pathCount < 3);
			path[pathCount++] = {
				.hdr = hdr,
				.block = currentBlock,
				.index = static_cast<uint16_t>(prevIndex),
				.indices = indices,
				.extents = nullptr
			};

			co_await enter(path[pathCount - 1]);

			auto &idx = indices[prevIndex];
			uint64_t nextBlock = idx.leaf();

			windows[pathCount] = co_await fs->accessMetadata(nextBlock, !lookup);
			currentBlock = nextBlock;
			hdr = reinterpret_cast<ExtentHeader *>(windows[pathCount].get());
		}

		assert(hdr->magic == EXT4_EXTENT_MAGIC);

		auto extents = hdr->extents();

		uint32_t prevIndex = 0;

		for(uint16_t i = 0; i < hdr->entries; i++) {
			auto &ext = extents[i];
			if(ext.block > blockIndex) {
				break;
			}

			prevIndex = i;
		}

		if(lookup) {
			if(!hdr->entries)
				co_return false;

			auto &extent = extents[prevIndex];
			if(extent.block > blockIndex || blockIndex - extent.block >= extent.length())
				co_return false;
		}

		path[pathCount++] = {
			.hdr = hdr,
			.block = currentBlock,
			.index = static_cast<uint16_t>(prevIndex),
			.indices = nullptr,
			.extents = extents
		};

		co_await enter(path[pathCount - 1]);

		for(int i = pathCount; i > 0; i--)
			if(co_await leave(path[i - 1]) == ExtentIterDecision::stop)
				break;

		co_return true;
	}

	FileSystem *fs;
	Inode *inode;
	bool lookup;
};

} // namespace blockfs:.ext2fs
