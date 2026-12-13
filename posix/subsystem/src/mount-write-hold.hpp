#pragma once

#include <memory>

struct MountView;

struct MountWriteHold {
	MountWriteHold() = default;

	explicit MountWriteHold(std::shared_ptr<MountView> view);

	MountWriteHold(MountWriteHold &&other) = default;

	MountWriteHold &operator=(MountWriteHold &&other);

	~MountWriteHold();

	bool acquire(std::shared_ptr<MountView> view);

	explicit operator bool () const {
		return view_ != nullptr;
	}
private:
	std::shared_ptr<MountView> view_ = nullptr;
};
