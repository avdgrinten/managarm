#include <fcntl.h>
#include <libdrm/drm_fourcc.h>

#include <bragi/helpers-std.hpp>
#include <core/dispatch.hpp>
#include "fs.bragi.hpp"
#include <helix/ipc.hpp>
#include "posix.bragi.hpp"
#include <protocols/ostrace/ostrace.hpp>
#include <print>

#include <core/clock.hpp>
#include "core/drm/core.hpp"
#include "core/drm/debug.hpp"
#include "core/drm/property.hpp"

namespace drm_core {

static constexpr auto primeFileOperations = protocols::fs::FileOperations{
	.seekAbs = &drm_core::PrimeFile::seekAbs,
	.seekRel = &drm_core::PrimeFile::seekRel,
	.seekEof = &drm_core::PrimeFile::seekEof,
	.accessMemory = &drm_core::PrimeFile::accessMemory,
	.ioctl = &drm_core::PrimeFile::ioctl,
	.pollWait = &drm_core::PrimeFile::pollWait,
	.pollStatus = &drm_core::PrimeFile::pollStatus,
};

}

namespace {

constinit protocols::ostrace::Event ostEvtRequest{"fs.request"};
constinit protocols::ostrace::UintAttribute ostAttrRequest{"request"};
constinit protocols::ostrace::UintAttribute ostAttrTime{"time"};
constinit protocols::ostrace::BragiAttribute ostBragi{managarm::fs::protocol_hash};

protocols::ostrace::Vocabulary ostVocabulary{
	ostEvtRequest,
	ostAttrRequest,
	ostAttrTime,
	ostBragi,
};

protocols::ostrace::Context ostContext{ostVocabulary};

}

async::detached drm_core::File::pageFlipEvent(std::unique_ptr<drm_core::Configuration> config,
		drm_core::File *self, uint64_t cookie, uint32_t crtc_id) {
	co_await config->waitForCompletion();
	self->_retirePageFlip(cookie, crtc_id);
}

async::detached drm_core::File::pageFlipEvent(std::unique_ptr<drm_core::Configuration> config,
		drm_core::File *self, uint64_t cookie, std::unordered_set<uint32_t> crtc_ids) {
	co_await config->waitForCompletion();
	for(auto id : crtc_ids)
		self->_retirePageFlip(cookie, id);
}

// Drivers use the configuration until the commit completes, even if no client waits for that.
static async::detached keepUntilCompletion(std::unique_ptr<drm_core::Configuration> config) {
	co_await config->waitForCompletion();
}

// Checks what clients pass for a framebuffer before the driver sees it. Linux: framebuffer_check() and
// drm_gem_fb_init_with_funcs()
static std::expected<std::shared_ptr<drm_core::FrameBuffer>, managarm::fs::Errors>
createFrameBuffer(drm_core::Device *device, std::shared_ptr<drm_core::BufferObject> bo,
		uint32_t width, uint32_t height, uint32_t format, uint32_t pitch, uint64_t modifier) {
	auto info = drm_core::getFormatInfo(format);
	// The requests only carry the buffer of the first plane.
	if (!info || info->planes != 1 || !width || !height)
		return std::unexpected{managarm::fs::Errors::ILLEGAL_ARGUMENT};
	if (pitch < uint64_t{width} * drm_core::getFormatBpp(*info, 0) / 8)
		return std::unexpected{managarm::fs::Errors::ILLEGAL_ARGUMENT};
	// The size of other layouts is up to the driver.
	if (modifier == DRM_FORMAT_MOD_LINEAR && bo->getSize() < uint64_t{pitch} * height)
		return std::unexpected{managarm::fs::Errors::ILLEGAL_ARGUMENT};
	return device->createFrameBuffer(std::move(bo), width, height, format, pitch, modifier);
}

struct drm_core::File::HandleIoctl {
	uint32_t id;
	timespec requestTimestamp = {};

	template <typename T>
	void logBragiRequest(T &req) {
		if(!ostContext.isActive())
			return;

		requestTimestamp = clk::getTimeSinceBoot();
		std::string reqHead;
		std::string reqTail;
		reqHead.resize(req.size_of_head());
		reqTail.resize(req.size_of_tail());
		bragi::limited_writer headWriter{reqHead.data(), reqHead.size()};
		bragi::limited_writer tailWriter{reqTail.data(), reqTail.size()};
		auto headOk = req.encode_head(headWriter);
		auto tailOk = req.encode_tail(tailWriter);
		assert(headOk);
		assert(tailOk);
		ostContext.emitWithTimestamp(
			ostEvtRequest,
			(requestTimestamp.tv_sec * 1'000'000'000) + requestTimestamp.tv_nsec,
			ostAttrTime((requestTimestamp.tv_sec * 1'000'000'000) + requestTimestamp.tv_nsec),
			ostBragi({reinterpret_cast<uint8_t *>(reqHead.data()), reqHead.size()}, {reinterpret_cast<uint8_t *>(reqTail.data()), reqTail.size()})
		);
	}

	void logBragiReply(auto &resp) {
		if(!ostContext.isActive())
			return;

		auto ts = clk::getTimeSinceBoot();
		std::string replyHead;
		std::string replyTail;
		replyHead.resize(resp.size_of_head());
		replyTail.resize(resp.size_of_tail());
		bragi::limited_writer headWriter{replyHead.data(), replyHead.size()};
		bragi::limited_writer tailWriter{replyTail.data(), replyTail.size()};
		auto headOk = resp.encode_head(headWriter);
		auto tailOk = resp.encode_tail(tailWriter);
		assert(headOk);
		assert(tailOk);
		ostContext.emitWithTimestamp(
			ostEvtRequest,
			(ts.tv_sec * 1'000'000'000) + ts.tv_nsec,
			ostAttrRequest(id),
			ostAttrTime((requestTimestamp.tv_sec * 1'000'000'000) + requestTimestamp.tv_nsec),
			ostBragi({reinterpret_cast<uint8_t *>(replyHead.data()), replyHead.size()}, {reinterpret_cast<uint8_t *>(replyTail.data()), replyTail.size()})
		);
	}

	template <typename Resp>
	async::result<std::expected<void, DispatchError>>
	sendError(helix::BorrowedDescriptor conversation, managarm::fs::Errors error) {
		Resp resp;
		resp.set_error(error);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation, helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	template <typename Resp>
	async::result<std::expected<void, DispatchError>>
	sendErrorWithTail(helix::BorrowedDescriptor conversation, managarm::fs::Errors error) {
		Resp resp;
		resp.set_error(error);

		auto [send_head, send_tail] = co_await helix_ng::exchangeMsgs(
			conversation, helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_head.error()));
		FRG_CO_TRY(checkClientIpc(send_tail.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlVersionRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlVersionReply resp;

		auto version = self->_device->driverVersion();
		auto info = self->_device->driverInfo();

		resp.set_version_major(std::get<0>(version));
		resp.set_version_minor(std::get<1>(version));
		resp.set_version_patchlevel(std::get<2>(version));

		resp.set_driver_name(std::get<0>(info));
		resp.set_driver_desc(std::get<1>(info));
		resp.set_driver_date(std::get<2>(info));

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_head, send_tail] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_head.error()));
		FRG_CO_TRY(checkClientIpc(send_tail.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetCapRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetCapReply resp;

		if (logDrmRequests)
			std::println("core/drm: GET_CAP()");

		resp.set_error(managarm::fs::Errors::SUCCESS);

		if (req.capability() == DRM_CAP_TIMESTAMP_MONOTONIC) {
			resp.set_value(1);
			if (logDrmRequests)
				std::println("\tCAP_TIMESTAMP_MONOTONIC supported");
		} else if (req.capability() == DRM_CAP_DUMB_BUFFER) {
			resp.set_value(1);
			if (logDrmRequests)
				std::println("\tCAP_DUMB_BUFFER supported");
		} else if (req.capability() == DRM_CAP_CRTC_IN_VBLANK_EVENT) {
			resp.set_value(1);
			if (logDrmRequests)
				std::println("\tCAP_CRTC_IN_VBLANK_EVENT supported");
		} else if (req.capability() == DRM_CAP_CURSOR_WIDTH) {
			resp.set_value(self->_device->getCursorWidth());
			if (logDrmRequests)
				std::println("\tCAP_CURSOR_WIDTH supported");
		} else if (req.capability() == DRM_CAP_CURSOR_HEIGHT) {
			resp.set_value(self->_device->getCursorHeight());
			if (logDrmRequests)
				std::println("\tCAP_CURSOR_HEIGHT supported");
		} else if (req.capability() == DRM_CAP_PRIME) {
			resp.set_value(DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT);
			if (logDrmRequests)
				std::println("\tCAP_PRIME supported");
		} else if (req.capability() == DRM_CAP_SYNCOBJ
				|| req.capability() == DRM_CAP_SYNCOBJ_TIMELINE) {
			resp.set_value(self->_device->getSyncobjSupport());
		} else if (req.capability() == DRM_CAP_ADDFB2_MODIFIERS) {
			resp.set_value(self->_device->getAddFb2ModifiersSupport());
			if (logDrmRequests)
				std::println(
					"\tCAP_ADDFB2_MODIFIERS {}supported", resp.value() ? "" : "un"
				);
		} else {
			std::println("\tUnknown capability {}", req.capability());
			resp.set_value(0);
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetResourcesRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetResourcesReply resp;

		if (logDrmRequests)
			std::println("core/drm: GETRESOURCES()");

		auto &crtcs = self->_device->getCrtcs();
		for(size_t i = 0; i < crtcs.size(); i++) {
			resp.add_crtc_ids(crtcs[i]->id());
			if (logDrmRequests)
				std::println("\tCRTC {}", crtcs[i]->id());
		}

		auto &encoders = self->_device->getEncoders();
		for(size_t i = 0; i < encoders.size(); i++) {
			resp.add_encoder_ids(encoders[i]->id());
			if (logDrmRequests)
				std::println("\tEncoder {}", encoders[i]->id());
		}

		auto &connectors = self->_device->getConnectors();
		for(size_t i = 0; i < connectors.size(); i++) {
			resp.add_connector_ids(connectors[i]->id());
			if (logDrmRequests)
				std::println("\tConnector {}", connectors[i]->id());
		}

		auto &fbs = self->getFrameBuffers();
		for(size_t i = 0; i < fbs.size(); i++) {
			resp.add_fb_ids(fbs[i]->id());
			if (logDrmRequests)
				std::println("\tFB {}", fbs[i]->id());
		}

		auto max_width = self->_device->getMaxWidth();
		auto max_height = self->_device->getMaxHeight();

		if(!max_width || !max_height) {
			std::println("\e[33mcore/drm: driver-supplied max width/height is empty, defaulting to 16384x16384\e[39m");
			max_width = 16384;
			max_height = 16384;
		}

		resp.set_min_width(self->_device->getMinWidth());
		resp.set_max_width(max_width);
		resp.set_min_height(self->_device->getMinHeight());
		resp.set_max_height(max_height);
		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_head, send_tail] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_head.error()));
		FRG_CO_TRY(checkClientIpc(send_tail.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetConnectorRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetConnectorReply resp;

		if (logDrmRequests)
			std::println("core/drm: GETCONNECTOR()");

		auto obj = self->_device->findObject(req.connector_id());
		if (!obj) {
			FRG_CO_TRY(co_await sendErrorWithTail<managarm::fs::DrmIoctlGetConnectorReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto conn = obj->asConnector();
		if (!conn) {
			FRG_CO_TRY(co_await sendErrorWithTail<managarm::fs::DrmIoctlGetConnectorReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		auto psbl_enc = conn->getPossibleEncoders();
		for(size_t i = 0; i < psbl_enc.size(); i++) {
			resp.add_encoders(psbl_enc[i]->id());
		}

		// TODO: check if we're current master
		if(req.max_modes() == 0)
			co_await conn->probe();

		resp.set_encoder_id(conn->currentEncoder() ? conn->currentEncoder()->id() : 0);
		resp.set_connector_type(conn->connectorType());
		resp.set_connector_type_id(0);
		resp.set_connection(conn->getCurrentStatus()); // DRM_MODE_CONNECTED
		resp.set_mm_width(conn->getPhysicalWidth());
		resp.set_mm_height(conn->getPhysicalHeight());
		resp.set_subpixel(conn->getSubpixel());
		resp.set_num_modes(conn->modeList().size());
		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto assignments = conn->getAssignments(self->_device);

		for(auto ass : assignments) {
			resp.add_obj_property_ids(ass.property->id());

			if(std::holds_alternative<IntPropertyType>(ass.property->propertyType())) {
				resp.add_obj_property_values(ass.intValue);
			} else if(std::holds_alternative<EnumPropertyType>(ass.property->propertyType())) {
				resp.add_obj_property_values(ass.intValue);
			} else if(std::holds_alternative<BlobPropertyType>(ass.property->propertyType())) {
				if(ass.blobValue) {
					resp.add_obj_property_values(ass.blobValue->id());
				} else {
					resp.add_obj_property_values(0);
				}
			} else if(std::holds_alternative<ObjectPropertyType>(ass.property->propertyType())) {
				if(ass.objectValue) {
					resp.add_obj_property_values(ass.objectValue->id());
				} else {
					resp.add_obj_property_values(0);
				}
			}

			if (logDrmRequests) {
				std::println("\tproperty {} '{}' = {}",
					std::to_underlying(ass.property->id()),
					ass.property->name(),
					resp.obj_property_values(resp.obj_property_values_size() - 1)
				);
			}
		}

		auto [send_head, send_tail, send_list] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(conn->modeList().data(), std::min(static_cast<size_t>(req.max_modes()), conn->modeList().size()) * sizeof(drm_mode_modeinfo))
		);
		FRG_CO_TRY(checkClientIpc(send_head.error()));
		FRG_CO_TRY(checkClientIpc(send_tail.error()));
		FRG_CO_TRY(checkClientIpc(send_list.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetEncoderRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetEncoderReply resp;

		if (logDrmRequests)
			std::println("core/drm: GETENCODER([{}])", req.encoder_id());

		auto obj = self->_device->findObject(req.encoder_id());
		if (!obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlGetEncoderReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto enc = obj->asEncoder();
		if (!enc) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlGetEncoderReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		resp.set_encoder_type(enc->getEncoderType());
		resp.set_crtc_id(enc->currentCrtc() ? enc->currentCrtc()->id() : 0);

		uint32_t crtc_mask = 0;
		for(auto crtc : enc->getPossibleCrtcs()) {
			crtc_mask |= 1 << crtc->index;
		}
		resp.set_possible_crtcs(crtc_mask);

		uint32_t clone_mask = 0;
		for(auto clone : enc->getPossibleClones()) {
			clone_mask |= 1 << clone->index;
		}
		resp.set_possible_clones(clone_mask);

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetPlaneRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetPlaneReply resp;

		if (logDrmRequests)
			std::println("core/drm: GETPLANE({})", req.plane_id());

		auto obj = self->_device->findObject(req.plane_id());
		if (!obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlGetPlaneReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto plane = obj->asPlane();
		if (!plane) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlGetPlaneReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		uint32_t crtc_mask = 0;
		for(auto crtc : plane->getPossibleCrtcs()) {
			crtc_mask |= 1 << crtc->index;
		}
		resp.set_possible_crtcs(crtc_mask);

		auto crtc = plane->drmState()->crtc;
		if(crtc != nullptr) {
			resp.set_crtc_id(crtc->id());
			if (logDrmRequests)
				std::println("\tCRTC {}", crtc->id());
		} else {
			resp.set_crtc_id(0);
		}

		auto fb = plane->getFrameBuffer();
		if(fb != nullptr) {
			resp.set_fb_id(fb->id());
			if (logDrmRequests)
				std::println("\tFB {}", fb->id());
		} else {
			resp.set_fb_id(0);
		}

		resp.set_gamma_size(0);
		resp.set_format_types(plane->getFormats().size());

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp, send_formats] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(plane->getFormats().data(),
				std::min(size_t{req.format_types()}, plane->getFormats().size()) * sizeof(uint32_t))
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		FRG_CO_TRY(checkClientIpc(send_formats.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlCreateDumbRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlCreateDumbReply resp;

		auto pair = self->_device->createDumb(req.width(), req.height(), req.bpp());
		if (!pair.first) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCreateDumbReply>(conversation, managarm::fs::Errors::NO_MEMORY));
			co_return {};
		}
		auto handle = self->createHandle(pair.first);
		resp.set_handle(handle);

		resp.set_pitch(pair.second);
		resp.set_size(pair.first->getSize());
		resp.set_error(managarm::fs::Errors::SUCCESS);

		if (logDrmRequests)
			std::println("core/drm: CREATE_DUMB({}x{}) -> <{}>",
				req.width(),
				req.height(),
				resp.handle()
			);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetFb2Request &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetFb2Reply resp;

		if (logDrmRequests)
			std::println("core/drm: GETFB2({})", req.fb_id());

		auto obj = self->_device->findObject(req.fb_id());
		if(!obj || !obj->asFrameBuffer()) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else {
			auto fb = obj->asFrameBuffer();
			resp.set_width(fb->getWidth());
			resp.set_height(fb->getHeight());
			resp.set_pixel_format(fb->format());
			resp.set_modifier(fb->getModifier());
			resp.set_error(managarm::fs::Errors::SUCCESS);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlAddFbRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlAddFbReply resp;

		auto bo = self->resolveHandle(req.handle());
		if (!bo) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlAddFbReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto buffer = bo->sharedBufferObject();

		// ADDFB passes the legacy bpp and depth instead of a fourcc.
		// ADDFB2 with a zero fourcc ends up here too and is rejected since its bpp is zero.
		bool legacy = !req.fourcc();
		auto fourcc = legacy ? convertLegacyFormat(req.bpp(), req.depth()) : req.fourcc();
		if (!fourcc) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlAddFbReply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}
		auto modifier = req.flags() & DRM_MODE_FB_MODIFIERS ? req.modifier() : DRM_FORMAT_MOD_LINEAR;

		auto fbOrError = createFrameBuffer(self->_device.get(), buffer, req.width(), req.height(),
				*fourcc, req.pitch(), modifier);
		if (!fbOrError) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlAddFbReply>(conversation, fbOrError.error()));
			co_return {};
		}
		auto fb = std::move(*fbOrError);
		self->attachFrameBuffer(fb);
		resp.set_fb_id(fb->id());
		resp.set_error(managarm::fs::Errors::SUCCESS);

		if (logDrmRequests)
			std::println("core/drm: {}({}x{}, pitch {}) -> [{}]",
				legacy ? "ADDFB" : "ADDFB2",
				req.width(),
				req.height(),
				req.pitch(),
				fb->id()
			);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlRmFbRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlRmFbReply resp;

		if (logDrmRequests)
			std::println("core/drm: RMFB([{}])", req.fb_id());

		auto obj = self->_device->findObject(req.fb_id());
		if (!obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlRmFbReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto fb = obj->asFrameBuffer();
		if (!fb) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlRmFbReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		self->detachFrameBuffer(fb);
		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlMapDumbRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlMapDumbReply resp;

		if (logDrmRequests)
			std::println("core/drm: MAP_DUMB(<{}>)", req.handle());

		auto bo = self->resolveHandle(req.handle());
		if (!bo) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlMapDumbReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto offset = co_await self->_device->mapBufferObject(bo->sharedBufferObject(),
				self->_mappingSpace);
		if (!offset) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlMapDumbReply>(conversation, managarm::fs::Errors::NO_MEMORY));
			co_return {};
		}

		resp.set_offset(*offset);
		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetCrtcRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetCrtcReply resp;

		if (logDrmRequests)
			std::println("core/drm: GETCRTC([{}])", req.crtc_id());

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto obj = self->_device->findObject(req.crtc_id());
		drm_mode_modeinfo mode_info;
		memset(&mode_info, 0, sizeof(mode_info));

		if (!obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlGetCrtcReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		auto crtc = obj->asCrtc();
		if (!crtc) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlGetCrtcReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		if(crtc->drmState()->mode) {
			memcpy(&mode_info, crtc->drmState()->mode->data(), sizeof(drm_mode_modeinfo));
			resp.set_mode_valid(1);
			resp.set_x(crtc->primaryPlane()->drmState()->src_x);
			resp.set_y(crtc->primaryPlane()->drmState()->src_y);
			/* TODO: wire up gamma once we support that */
			resp.set_gamma_size(0);
			auto fb = crtc->primaryPlane()->drmState()->fb;
			resp.set_fb_id(fb ? fb->id() : 0);
		}else{
			memset(&mode_info, 0, sizeof(drm_mode_modeinfo));
			resp.set_mode_valid(0);
		}

		auto [send_resp, send_mode] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(&mode_info, sizeof(drm_mode_modeinfo))
		);

		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		FRG_CO_TRY(checkClientIpc(send_mode.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSetCrtcRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble preamble,
		drm_core::File *self
	) {
		std::vector<char> mode_buffer;
		mode_buffer.resize(sizeof(drm_mode_modeinfo));

		auto tail = co_await dispatchTail(req, conversation, preamble,
			helix_ng::recvBuffer(mode_buffer.data(), sizeof(drm_mode_modeinfo))
		);
		if (!tail)
			co_return std::unexpected{tail.error()};
		logBragiRequest(req);

		if (logDrmRequests)
			std::println("core/drm: SETCRTC()");

		managarm::fs::DrmIoctlSetCrtcReply resp;

		auto obj = self->_device->findObject(req.crtc_id());
		if (!obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetCrtcReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto crtc = obj->asCrtc();
		if (!crtc) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetCrtcReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		std::vector<drm_core::Assignment> assignments;
		if(req.mode_valid()) {
			auto mode_blob = self->_device->registerBlob(std::move(mode_buffer));
			auto mode = reinterpret_cast<const drm_mode_modeinfo *>(mode_blob->data());
			std::shared_ptr<ModeObject> fb;
			if (req.fb_id() == UINT32_C(-1)) {
				// Keep the current framebuffer of the primary plane.
				auto current = crtc->primaryPlane()->getFrameBuffer();
				if (!current) {
					FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetCrtcReply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
					co_return {};
				}
				fb = current->sharedModeObject();
			} else {
				fb = self->_device->findObject(req.fb_id());
			}
			if (!fb || fb->type() != ObjectType::frameBuffer) {
				FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetCrtcReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
				co_return {};
			}

			// Written such that it cannot overflow for large x/y.
			auto fbWidth = fb->asFrameBuffer()->getWidth();
			auto fbHeight = fb->asFrameBuffer()->getHeight();
			if (mode->hdisplay > fbWidth || req.x() > fbWidth - mode->hdisplay
			    || mode->vdisplay > fbHeight || req.y() > fbHeight - mode->vdisplay) {
				FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetCrtcReply>(conversation, managarm::fs::Errors::NO_SPACE_LEFT));
				co_return {};
			}

			assignments.push_back(Assignment::withInt(crtc->sharedModeObject(), self->_device->activeProperty(), true));
			assignments.push_back(Assignment::withBlob(crtc->sharedModeObject(), self->_device->modeIdProperty(), mode_blob));
			assignments.push_back(Assignment::withModeObj(crtc->primaryPlane()->sharedModeObject(), self->_device->fbIdProperty(), fb));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->srcWProperty(), uint64_t{mode->hdisplay} << 16));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->srcHProperty(), uint64_t{mode->vdisplay} << 16));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->srcXProperty(), uint64_t{req.x()} << 16));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->srcYProperty(), uint64_t{req.y()} << 16));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->crtcWProperty(), mode->hdisplay));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->crtcHProperty(), mode->vdisplay));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->crtcXProperty(), 0));
			assignments.push_back(Assignment::withInt(crtc->primaryPlane()->sharedModeObject(), self->_device->crtcYProperty(), 0));

			for(auto connectorId : req.connector_ids()) {
				auto con = self->_device->findObject(connectorId);
				if (!con) {
					FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetCrtcReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
					co_return {};
				}

				assignments.push_back(Assignment::withModeObj(con, self->_device->crtcIdProperty(), crtc->sharedModeObject()));
			}
		}else{
			assignments.push_back(Assignment::withInt(crtc->sharedModeObject(), self->_device->activeProperty(), false));
			assignments.push_back(Assignment::withBlob(crtc->sharedModeObject(), self->_device->modeIdProperty(), nullptr));
		}

		auto config = self->_device->createConfiguration();
		auto state = self->_device->atomicState();
		auto valid = config->capture(assignments, state);
		if(!valid) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetCrtcReply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}
		config->commit(std::move(state));

		co_await config->waitForCompletion();

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlPageFlipRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlPageFlipReply resp;

		if (logDrmRequests)
			std::println("core/drm: PAGE_FLIP()");

		auto obj = self->_device->findObject(req.crtc_id());
		if (!obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlPageFlipReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto crtc = obj->asCrtc();
		if (!crtc) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlPageFlipReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		std::vector<drm_core::Assignment> assignments;

		auto fb = self->_device->findObject(req.fb_id());
		if (!fb) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlPageFlipReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		assignments.push_back(Assignment::withModeObj(crtc->primaryPlane()->sharedModeObject(), self->_device->fbIdProperty(), fb));
		assignments.push_back(Assignment::withModeObj(crtc->primaryPlane()->sharedModeObject(), self->_device->crtcIdProperty(), crtc->sharedModeObject()));

		auto config = self->_device->createConfiguration();
		auto state = self->_device->atomicState();
		auto valid = config->capture(assignments, state);
		if(!valid) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlPageFlipReply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}
		config->commit(std::move(state));

		if(req.flags() & DRM_MODE_PAGE_FLIP_EVENT)
			self->pageFlipEvent(std::move(config), self, req.cookie(), crtc->id());
		else
			keepUntilCompletion(std::move(config));

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlDirtyFbRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble preamble,
		drm_core::File *self
	) {
		auto tail = co_await dispatchTail(req, conversation, preamble);
		if (!tail)
			co_return std::unexpected{tail.error()};
		logBragiRequest(req);
		managarm::fs::DrmIoctlDirtyFbReply resp;

		if (logDrmRequests)
			std::println("core/drm: DIRTYFB()");

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto obj = self->_device->findObject(req.fb_id());
		if(!obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlDirtyFbReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		auto fb = obj->asFrameBuffer();
		if (!fb) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlDirtyFbReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		fb->notifyDirty();

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlCursorRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlCursorReply resp;

		if (logDrmRequests)
			std::println("core/drm: MODE_CURSOR()");

		auto crtc_obj = self->_device->findObject(req.crtc_id());
		if (!crtc_obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursorReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto crtc = crtc_obj->asCrtc();
		if (!crtc) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursorReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		auto cursor_plane = crtc->cursorPlane();

		if (cursor_plane == nullptr) {
			resp.set_error(managarm::fs::Errors::NO_BACKING_DEVICE);
			auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);
			FRG_CO_TRY(checkClientIpc(send_resp.error()));
			co_return {};
		}

		std::vector<Assignment> assignments;
		if (req.flags() == DRM_MODE_CURSOR_BO) {
			resp.set_error(managarm::fs::Errors::SUCCESS);
			auto bo = self->resolveHandle(req.handle());
			auto width = req.width();
			auto height = req.height();

			assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->srcWProperty(), width << 16));
			assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->srcHProperty(), height << 16));

			if (bo) {
				auto fb = createFrameBuffer(self->_device.get(), bo->sharedBufferObject(), width, height, DRM_FORMAT_ARGB8888, width * 4, DRM_FORMAT_MOD_LINEAR);
				if (!fb) {
					FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursorReply>(conversation, fb.error()));
					co_return {};
				}
				assignments.push_back(Assignment::withModeObj(crtc->cursorPlane()->sharedModeObject(), self->_device->fbIdProperty(), *fb));
			} else {
				assignments.push_back(Assignment::withModeObj(crtc->cursorPlane()->sharedModeObject(), self->_device->fbIdProperty(), nullptr));
			}
		}else if (req.flags() == DRM_MODE_CURSOR_MOVE) {
			resp.set_error(managarm::fs::Errors::SUCCESS);
			auto x = req.x();
			auto y = req.y();

			assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->crtcXProperty(), x));
			assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->crtcYProperty(), y));
		}else{
			printf("\e[35mcore/drm: invalid request whilst handling DRM_IOCTL_MODE_CURSOR\e[39m\n");
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto config = self->_device->createConfiguration();
		auto state = self->_device->atomicState();
		auto valid = config->capture(assignments, state);
		if(!valid) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursorReply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}
		config->commit(std::move(state));

		co_await config->waitForCompletion();

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlCursor2Request &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlCursor2Reply resp;

		if (logDrmRequests)
			std::println("core/drm: MODE_CURSOR2()");

		auto crtc_obj = self->_device->findObject(req.crtc_id());
		if (!crtc_obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursor2Reply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto crtc = crtc_obj->asCrtc();
		if (!crtc) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursor2Reply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		auto cursor_plane = crtc->cursorPlane();

		if(cursor_plane == nullptr) {
			resp.set_error(managarm::fs::Errors::NO_BACKING_DEVICE);

			auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
				helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
			);
			FRG_CO_TRY(checkClientIpc(send_resp.error()));
			co_return {};
		}

		std::vector<Assignment> assignments;
		resp.set_error(managarm::fs::Errors::SUCCESS);
		auto bo = self->resolveHandle(req.handle());
		auto width = req.width();
		auto height = req.height();

		assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->srcWProperty(), width << 16));
		assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->srcHProperty(), height << 16));

		if(bo) {
			auto fb = createFrameBuffer(self->_device.get(), bo->sharedBufferObject(), width, height, DRM_FORMAT_ARGB8888, width * 4, DRM_FORMAT_MOD_LINEAR);
			if (!fb) {
				FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursor2Reply>(conversation, fb.error()));
				co_return {};
			}
			assignments.push_back(Assignment::withModeObj(crtc->cursorPlane()->sharedModeObject(), self->_device->fbIdProperty(), *fb));
		} else {
			assignments.push_back(Assignment::withModeObj(crtc->cursorPlane()->sharedModeObject(), self->_device->fbIdProperty(), nullptr));
		}

		auto x = req.x();
		auto y = req.y();

		assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->crtcXProperty(), x));
		assignments.push_back(Assignment::withInt(cursor_plane->sharedModeObject(), self->_device->crtcYProperty(), y));

		auto config = self->_device->createConfiguration();
		auto state = self->_device->atomicState();
		auto valid = config->capture(assignments, state);
		if(!valid) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlCursor2Reply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}
		config->commit(std::move(state));

		co_await config->waitForCompletion();

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlDestroyDumbRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		if (logDrmRequests)
			std::println("core/drm: DESTROY_DUMB({})", req.handle());

		self->_buffers.erase(req.handle());
		self->_allocator.free(req.handle());

		managarm::fs::DrmIoctlDestroyDumbReply resp;

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSetClientCapRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlSetClientCapReply resp;

		if (logDrmRequests)
			std::println("core/drm: SET_CLIENT_CAP()");

		if(req.capability() == DRM_CLIENT_CAP_STEREO_3D) {
			std::println("\e[31mcore/drm: DRM client cap for stereo 3D unsupported\e[39m");
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else if(req.capability() == DRM_CLIENT_CAP_UNIVERSAL_PLANES) {
			self->universalPlanes = true;
			resp.set_error(managarm::fs::Errors::SUCCESS);
		} else if(req.capability() == DRM_CLIENT_CAP_ATOMIC) {
			self->atomic = true;
			self->universalPlanes = true;
			resp.set_error(managarm::fs::Errors::SUCCESS);
		} else if(req.capability() == DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT) {
			std::println("\e[31mcore/drm: DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT is stubbed\e[39m");
			resp.set_error(managarm::fs::Errors::SUCCESS);
		} else {
			std::println("\e[31mcore/drm: Attempt to set unknown client capability {}\e[39m", req.capability());
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlObjGetPropertiesRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlObjGetPropertiesReply resp;

		auto obj = self->_device->findObject(req.obj_id());
		if (!obj) {
			FRG_CO_TRY(co_await sendErrorWithTail<managarm::fs::DrmIoctlObjGetPropertiesReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		resp.set_error(managarm::fs::Errors::SUCCESS);

		if (logDrmRequests)
			std::println("core/drm: GETPROPERTIES([{}])", req.obj_id());

		for(auto ass : obj->getAssignments(self->_device)) {
			resp.add_obj_property_ids(ass.property->id());

			if(std::holds_alternative<IntPropertyType>(ass.property->propertyType())) {
				resp.add_obj_property_values(ass.intValue);

				if (logDrmRequests)
					std::println("\t{} -> int {}", ass.property->name(), ass.intValue);
			} else if(std::holds_alternative<EnumPropertyType>(ass.property->propertyType())) {
				resp.add_obj_property_values(ass.intValue);

				if (logDrmRequests) {
					auto enuminfo = ass.property->enumInfo();
					std::string enum_name = "<invalid>";
					if(enuminfo.contains(ass.intValue)) {
						enum_name = enuminfo.at(ass.intValue);
					}
					std::println("\t{} -> enum {} ({})", ass.property->name(), enum_name, ass.intValue);
				}
			} else if(std::holds_alternative<BlobPropertyType>(ass.property->propertyType())) {
				if(ass.blobValue) {
					resp.add_obj_property_values(ass.blobValue->id());
					if (logDrmRequests)
						std::println("\t{} -> blob [{}]", ass.property->name(), ass.blobValue->id());
				} else {
					resp.add_obj_property_values(0);
				}
			} else if(std::holds_alternative<ObjectPropertyType>(ass.property->propertyType())) {
				if(ass.objectValue) {
					resp.add_obj_property_values(ass.objectValue->id());
				} else {
					resp.add_obj_property_values(0);
				}
			}
		}

		if(!resp.obj_property_ids_size()) {
			std::println("\e[31mcore/drm: No properties found for object [{}]\e[39m", req.obj_id());
		}

		auto [send_head, send_tail] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_head.error()));
		FRG_CO_TRY(checkClientIpc(send_tail.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetPropertyRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetPropertyReply resp;

		uint32_t prop_id = req.property_id();
		auto prop = self->_device->getProperty(prop_id);

		if (logDrmRequests) {
			std::string prop_name = (prop) ? prop->name() : "<invalid>";
			std::println("core/drm: GETPROPERTY({} [{}])", prop_name, prop_id);
		}

		if(prop) {
			if(std::holds_alternative<IntPropertyType>(prop->propertyType())) {
				uint32_t type = prop->flags() & (DRM_MODE_PROP_LEGACY_TYPE | DRM_MODE_PROP_EXTENDED_TYPE);
				switch(type) {
					case DRM_MODE_PROP_RANGE: {
						resp.add_property_vals(prop->rangeMin());
						resp.add_property_vals(prop->rangeMax());
						break;
					}
					case DRM_MODE_PROP_SIGNED_RANGE: {
						resp.add_property_vals(prop->signedRangeMin());
						resp.add_property_vals(prop->signedRangeMax());
						break;
					}
					default: {
						std::println("core/drm: int property type {} is unhandled by DRM_IOCTL_MODE_GETPROPERTY", type);
						break;
					}
				}
			} else if(std::holds_alternative<ObjectPropertyType>(prop->propertyType())) {
				resp.add_property_vals(prop->typeFlags());
			} else if(std::holds_alternative<EnumPropertyType>(prop->propertyType())) {
				for(auto &[value, name] : prop->enumInfo()) {
					resp.add_enum_value(value);
					resp.add_enum_name(name);
				}
			}

			resp.set_property_name(prop->name());
			resp.set_property_flags(prop->flags());

			resp.set_error(managarm::fs::Errors::SUCCESS);
		} else {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto [send_head, send_tail] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_head.error()));
		FRG_CO_TRY(checkClientIpc(send_tail.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSetPropertyRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlSetPropertyReply resp;

		if (logDrmRequests)
			std::println("core/drm: SETPROPERTY()");

		std::vector<drm_core::Assignment> assignments;

		auto config = self->_device->createConfiguration();
		auto state = self->_device->atomicState();

		auto mode_obj = self->_device->findObject(req.obj_id());
		if (!mode_obj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetPropertyReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		auto prop = self->_device->getProperty(req.property_id());
		if (!prop) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetPropertyReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}
		auto value = req.property_value();
		auto prop_type = prop->propertyType();


		if(std::holds_alternative<IntPropertyType>(prop_type)) {
			assignments.push_back(Assignment::withInt(mode_obj, prop.get(), value));
		} else if(std::holds_alternative<EnumPropertyType>(prop_type)) {
			assignments.push_back(Assignment::withInt(mode_obj, prop.get(), value));
		} else if(std::holds_alternative<BlobPropertyType>(prop_type)) {
			auto blob = self->_device->findBlob(value);
			assignments.push_back(Assignment::withBlob(mode_obj, prop.get(), blob));
		} else if(std::holds_alternative<ObjectPropertyType>(prop_type)) {
			auto obj = self->_device->findObject(value);
			assignments.push_back(Assignment::withModeObj(mode_obj, prop.get(), obj));
		}

		auto valid = config->capture(assignments, state);
		if(!valid) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSetPropertyReply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}

		config->commit(std::move(state));
		co_await config->waitForCompletion();

		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetPlaneResourcesRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetPlaneResourcesReply resp;

		auto &crtcs = self->_device->getCrtcs();
		for(size_t i = 0; i < crtcs.size(); i++) {
			resp.add_plane_res(crtcs[i]->primaryPlane()->id());

			if(crtcs[i]->cursorPlane()) {
				resp.add_plane_res(crtcs[i]->cursorPlane()->id());
			}
		}

		resp.set_error(managarm::fs::Errors::SUCCESS);

		if (logDrmRequests)
			std::println("core/drm: GETPLANERESOURCES()");

		auto [send_head, send_tail] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadTail(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_head.error()));
		FRG_CO_TRY(checkClientIpc(send_tail.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGetPropBlobRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGetPropBlobReply resp;

		auto blob = self->_device->findBlob(req.blob_id());

		if (logDrmRequests)
			std::println("core/drm: GETPROPBLOB([{}]{})",
				req.blob_id(),
				(!blob) ? " (invalid)" : ""
			);

		if(blob) {
			resp.set_property_blob_size(blob->size());
			resp.set_error(managarm::fs::Errors::SUCCESS);
		} else {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto [send_resp, send_data] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(blob ? blob->data() : nullptr,
				std::min(blob ? blob->size() : 0, size_t{req.blob_size()}))
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		FRG_CO_TRY(checkClientIpc(send_data.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlCreatePropBlobRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		std::vector<char> blob_data;
		blob_data.resize(req.blob_size());

		auto [recv_buffer] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::recvBuffer(blob_data.data(), blob_data.size())
		);
		FRG_CO_TRY(checkClientIpc(recv_buffer.error()));

		managarm::fs::DrmIoctlCreatePropBlobReply resp;

		if(!req.blob_size()) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else {
			auto blob = self->_device->registerBlob(std::move(blob_data));

			resp.set_blob_id(blob->id());
			resp.set_error(managarm::fs::Errors::SUCCESS);
		}

		if (logDrmRequests)
			std::println("core/drm: CREATEPROPBLOB() -> [{}]", resp.blob_id());

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlDestroyPropBlobRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlDestroyPropBlobReply resp;

		if(!self->_device->deleteBlob(req.blob_id())) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else {
			resp.set_error(managarm::fs::Errors::SUCCESS);
		}

		if (logDrmRequests)
			std::println("core/drm: DESTROYPROPBLOB([{}])", req.blob_id());

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlAtomicRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble preamble,
		drm_core::File *self
	) {
		auto tail = co_await dispatchTail(req, conversation, preamble);
		if (!tail)
			co_return std::unexpected{tail.error()};
		logBragiRequest(req);
		managarm::fs::DrmIoctlAtomicReply resp;

		if (logDrmRequests)
			std::println("core/drm: ATOMIC()");

		size_t prop_count = 0;
		std::vector<drm_core::Assignment> assignments;

		std::unordered_set<uint32_t> crtc_ids;

		auto config = self->_device->createConfiguration();
		auto state = self->_device->atomicState();

		if(!self->atomic || req.flags() & ~DRM_MODE_ATOMIC_FLAGS || ((req.flags() & DRM_MODE_ATOMIC_TEST_ONLY) && (req.flags() & DRM_MODE_PAGE_FLIP_EVENT))) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
			goto send;
		}

		for(size_t i = 0; i < req.obj_ids_size(); i++) {
			auto mode_obj = self->_device->findObject(req.obj_ids(i));
			assert(mode_obj);

			if (logDrmRequests) {
				switch(mode_obj->type()) {
					case ObjectType::crtc:
						std::println("\tCRTC (ID {})", mode_obj->id());
						break;
					case ObjectType::connector:
						std::println("\tConnector (ID {})", mode_obj->id());
						break;
					case ObjectType::encoder:
						std::println("\tEncoder (ID {})", mode_obj->id());
						break;
					case ObjectType::frameBuffer:
						std::println("\tFB (ID {})", mode_obj->id());
						break;
					case ObjectType::plane:
						std::println("\tPlane (ID {})", mode_obj->id());
						break;
				}
			}

			if(mode_obj->type() == ObjectType::crtc) {
				crtc_ids.insert(mode_obj->id());
			}else if(mode_obj->type() == ObjectType::plane) {
				auto crtc = mode_obj->asPlane()->drmState()->crtc;
				if(crtc)
					crtc_ids.insert(crtc->id());
			}else if(mode_obj->type() == ObjectType::connector) {
				auto crtc = mode_obj->asConnector()->drmState()->crtc;
				if(crtc)
					crtc_ids.insert(crtc->id());
			}

			for(size_t j = 0; j < req.prop_counts(i); j++) {
				auto prop = self->_device->getProperty(req.props(prop_count + j));
				assert(prop);
				auto value = req.prop_values(prop_count + j);

				auto prop_type = prop->propertyType();

				if(std::holds_alternative<IntPropertyType>(prop_type)) {
					assignments.push_back(Assignment::withInt(mode_obj, prop.get(), value));
					if (logDrmRequests)
						std::println("\t\t{} = {} (int)", prop->name(), value);
				} else if(std::holds_alternative<EnumPropertyType>(prop_type)) {
					assignments.push_back(Assignment::withInt(mode_obj, prop.get(), value));
					if (logDrmRequests)
						std::println("\t\t{} = {} {} (enum)", prop->name(), value, prop->enumInfo().at(value));
				} else if(std::holds_alternative<BlobPropertyType>(prop_type)) {
					auto blob = self->_device->findBlob(value);

					assignments.push_back(Assignment::withBlob(mode_obj, prop.get(), blob));
					if (logDrmRequests)
						std::println("\t\t{} = {} (blob)", prop->name(), blob ? std::to_string(blob->id()) : "<none>");
				} else if(std::holds_alternative<ObjectPropertyType>(prop_type)) {
					auto obj = self->_device->findObject(value);

					assignments.push_back(Assignment::withModeObj(mode_obj, prop.get(), obj));
					if (logDrmRequests)
						std::println("\t\t{} = {} (modeobject)", prop->name(), obj ? std::to_string(obj->id()) : "<none>");
				}
			}

			prop_count += req.prop_counts(i);
		}

		{
			auto valid = config->capture(assignments, state);
			if(!valid) {
				FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlAtomicReply>(conversation, managarm::fs::Errors::ILLEGAL_ARGUMENT));
				co_return {};
			}
		}

		if(!(req.flags() & DRM_MODE_ATOMIC_TEST_ONLY)) {
			if (logDrmRequests)
				std::println("\tCommitting configuration ...");
			config->commit(std::move(state));
			if(!(req.flags() & DRM_MODE_ATOMIC_NONBLOCK))
				co_await config->waitForCompletion();
		}

		if(req.flags() & DRM_MODE_PAGE_FLIP_EVENT) {
			self->pageFlipEvent(std::move(config), self, req.cookie(), std::move(crtc_ids));
		} else if(!(req.flags() & DRM_MODE_ATOMIC_TEST_ONLY)) {
			keepUntilCompletion(std::move(config));
		}

		resp.set_error(managarm::fs::Errors::SUCCESS);

	send:
		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlPrimeHandleToFdRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlPrimeHandleToFdReply resp;

		if (logDrmRequests)
			std::println("core/drm: PRIME_HANDLE_TO_FD(<{}>)", req.prime_handle());

		// Extract the credentials of the calling thread in order to locate it in POSIX for attaching the file
		auto [proc_creds] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::extractCredentials());
		FRG_CO_TRY(checkClientIpc(proc_creds.error()));

		auto bo = self->resolveHandle(req.prime_handle());
		if (!bo) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlPrimeHandleToFdReply>(conversation, managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		// Create the lane used for serving the PRIME fd
		helix::UniqueLane local_lane, remote_lane;
		std::tie(local_lane, remote_lane) = helix::createStream(true);

		// 'export' the object so that we can locate it from other threads, too
		char creds_data[16];
		HEL_CHECK(helGetCredentials(remote_lane.getHandle(), 0, creds_data));
		auto buffer = bo->sharedBufferObject();
		auto file = smarter::make_shared<drm_core::PrimeFile>(self->_device,
				buffer, helix_ng::Credentials{{creds_data}});
		co_await buffer->installInto(file->_mappingSpace, 0);

		// Start serving the file
		async::detach(protocols::fs::servePassthrough(
				std::move(local_lane), file, &drm_core::primeFileOperations));

		auto fd = co_await self->_device->serveFd(helix::BorrowedDescriptor(remote_lane),
				proc_creds.credentials(), req.flags() & DRM_CLOEXEC);
		if (!fd) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlPrimeHandleToFdReply>(conversation, fd.error()));
			co_return {};
		}

		resp.set_error(managarm::fs::Errors::SUCCESS);
		resp.set_prime_fd(*fd);
		if (logDrmRequests)
			std::println("\t-> {{}}", *fd);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlPrimeFdToHandleRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlPrimeFdToHandleReply resp;

		if (logDrmRequests)
			std::println("core/drm: PRIME_FD_TO_HANDLE({{can't resolve credentials yet}})");

		// extract the credentials of the lane that served the PRIME fd, as this is keying our maps that keep track of it
		auto [creds] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::extractCredentials());
		FRG_CO_TRY(checkClientIpc(creds.error()));

		// 'import' the BufferObject while returning or creating the DRM handle that references it
		helix_ng::Credentials credentials = creds.credentials();
		auto [bo, handle] = self->importBufferObject(credentials);

		if(bo) {
			resp.set_error(managarm::fs::Errors::SUCCESS);
			resp.set_prime_handle(handle);
			if (logDrmRequests)
				std::println("\t-> <{}>", handle);
		} else {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlGemCloseRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlGemCloseReply resp;

		if (logDrmRequests)
			std::println("core/drm: DRM_IOCTL_GEM_CLOSE({})", req.handle());

		if (self->_buffers.erase(req.handle())) {
			self->_allocator.free(req.handle());
			resp.set_error(managarm::fs::Errors::SUCCESS);
		} else {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(
			conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
			co_return {};
	}

	// Resolves all handles. Returns std::nullopt if any of them does not refer to a syncobj.
	static std::optional<std::vector<std::shared_ptr<drm_core::Syncobj>>>
	resolveSyncobjHandles(drm_core::File *self, const std::vector<uint32_t> &handles) {
		std::vector<std::shared_ptr<drm_core::Syncobj>> syncobjs;
		for (auto handle : handles) {
			auto syncobj = self->resolveSyncobjHandle(handle);
			if (!syncobj)
				return std::nullopt;
			syncobjs.push_back(std::move(syncobj));
		}
		return syncobjs;
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjCreateRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlSyncobjCreateReply resp;

		if (!self->_device->getSyncobjSupport()) {
			resp.set_error(managarm::fs::Errors::NOT_SUPPORTED);
		} else if (req.flags() & ~DRM_SYNCOBJ_CREATE_SIGNALED) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else {
			auto syncobj = std::make_shared<drm_core::Syncobj>();
			if (req.flags() & DRM_SYNCOBJ_CREATE_SIGNALED)
				syncobj->replaceFences({});
			resp.set_error(managarm::fs::Errors::SUCCESS);
			resp.set_handle(self->createSyncobjHandle(std::move(syncobj)));
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjDestroyRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlSyncobjDestroyReply resp;

		if (!self->_device->getSyncobjSupport()) {
			resp.set_error(managarm::fs::Errors::NOT_SUPPORTED);
		} else if (self->_syncobjs.erase(req.handle())) {
			self->_syncobjAllocator.free(req.handle());
			resp.set_error(managarm::fs::Errors::SUCCESS);
		} else {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjHandleToFdRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);

		auto [proc_creds] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::extractCredentials());
		FRG_CO_TRY(checkClientIpc(proc_creds.error()));

		if (!self->_device->getSyncobjSupport()) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjHandleToFdReply>(conversation,
					managarm::fs::Errors::NOT_SUPPORTED));
			co_return {};
		}
		if (req.flags() & ~DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjHandleToFdReply>(conversation,
					managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}

		auto syncobj = self->resolveSyncobjHandle(req.handle());
		if (!syncobj) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjHandleToFdReply>(conversation,
					managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		std::expected<int, managarm::fs::Errors> fd;
		if (req.flags() & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE) {
			auto fences = syncobj->findFences(0);
			if (!fences) {
				FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjHandleToFdReply>(conversation,
						managarm::fs::Errors::ILLEGAL_ARGUMENT));
				co_return {};
			}
			fd = co_await drm_core::createSyncFile(self->_device, std::move(*fences),
					proc_creds.credentials());
		} else {
			fd = co_await drm_core::createSyncobjFile(self->_device, std::move(syncobj),
					proc_creds.credentials());
		}
		if (!fd) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjHandleToFdReply>(conversation, fd.error()));
			co_return {};
		}

		managarm::fs::DrmIoctlSyncobjHandleToFdReply resp;
		resp.set_error(managarm::fs::Errors::SUCCESS);
		resp.set_fd(*fd);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjFdToHandleRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);
		managarm::fs::DrmIoctlSyncobjFdToHandleReply resp;

		auto [creds] = co_await helix_ng::exchangeMsgs(conversation, helix_ng::extractCredentials());
		FRG_CO_TRY(checkClientIpc(creds.error()));

		if (!self->_device->getSyncobjSupport()) {
			resp.set_error(managarm::fs::Errors::NOT_SUPPORTED);
		} else if (req.flags() & ~DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else if (req.flags() & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) {
			// Like on Linux, this replaces the fences of an existing syncobj.
			auto syncobj = self->resolveSyncobjHandle(req.handle());
			// Fails for sync_files of other devices (like SYNC_IOC_MERGE).
			auto file = self->_device->findSyncFile(creds.credentials());
			if (!syncobj) {
				resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
			} else if (!file) {
				resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
			} else {
				syncobj->replaceFences(file->fences());
				resp.set_error(managarm::fs::Errors::SUCCESS);
				resp.set_handle(req.handle());
			}
		} else {
			auto file = self->_device->findSyncobjFile(creds.credentials());
			if (!file) {
				resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
			} else {
				resp.set_error(managarm::fs::Errors::SUCCESS);
				resp.set_handle(self->createSyncobjHandle(file->syncobj()));
			}
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjWaitRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble preamble,
		drm_core::File *self
	) {
		auto tail = co_await dispatchTail(req, conversation, preamble);
		if (!tail)
			co_return std::unexpected{tail.error()};
		logBragiRequest(req);

		constexpr uint32_t supportedFlags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL
				| DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE
				| DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE;

		auto &handles = req.handles();
		auto &points = req.points();
		if (!self->_device->getSyncobjSupport()) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjWaitReply>(conversation,
					managarm::fs::Errors::NOT_SUPPORTED));
			co_return {};
		}
		if ((req.flags() & ~supportedFlags)
				|| (!points.empty() && points.size() != handles.size())) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjWaitReply>(conversation,
					managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}

		auto syncobjs = resolveSyncobjHandles(self, handles);
		if (!syncobjs) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjWaitReply>(conversation,
					managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		std::vector<drm_core::SyncobjWait> waits;
		for (size_t i = 0; i < handles.size(); ++i) {
			uint64_t point = points.empty() ? 0 : points[i];
			// Like on Linux, all fences must be submitted unless we are asked to wait for that.
			if (!(req.flags() & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)
					&& !(*syncobjs)[i]->findFences(point)) {
				FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjWaitReply>(conversation,
						managarm::fs::Errors::ILLEGAL_ARGUMENT));
				co_return {};
			}
			waits.push_back({std::move((*syncobjs)[i]), point});
		}

		// Deadline hints (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE) are ignored, like for sync_files.
		auto deadline = static_cast<uint64_t>(std::max(req.timeout_nsec(), int64_t{0}));
		auto first = co_await drm_core::waitSyncobjs(std::move(waits),
				req.flags() & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
				req.flags() & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, deadline);

		managarm::fs::DrmIoctlSyncobjWaitReply resp;
		resp.set_error(managarm::fs::Errors::SUCCESS);
		resp.set_timed_out(!first);
		resp.set_first_signaled(first.value_or(0));

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjResetRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble preamble,
		drm_core::File *self
	) {
		auto tail = co_await dispatchTail(req, conversation, preamble);
		if (!tail)
			co_return std::unexpected{tail.error()};
		logBragiRequest(req);
		managarm::fs::DrmIoctlSyncobjResetReply resp;

		if (!self->_device->getSyncobjSupport()) {
			resp.set_error(managarm::fs::Errors::NOT_SUPPORTED);
		} else if (req.handles().empty()) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else if (auto syncobjs = resolveSyncobjHandles(self, req.handles()); !syncobjs) {
			resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
		} else {
			for (auto &syncobj : *syncobjs)
				syncobj->reset();
			resp.set_error(managarm::fs::Errors::SUCCESS);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjSignalRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble preamble,
		drm_core::File *self
	) {
		auto tail = co_await dispatchTail(req, conversation, preamble);
		if (!tail)
			co_return std::unexpected{tail.error()};
		logBragiRequest(req);
		managarm::fs::DrmIoctlSyncobjSignalReply resp;

		auto &points = req.points();
		if (!self->_device->getSyncobjSupport()) {
			resp.set_error(managarm::fs::Errors::NOT_SUPPORTED);
		} else if (req.handles().empty()
				|| (!points.empty() && points.size() != req.handles().size())) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else if (auto syncobjs = resolveSyncobjHandles(self, req.handles()); !syncobjs) {
			resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
		} else {
			// Like on Linux, TIMELINE_SIGNAL appends a point even for point 0.
			for (size_t i = 0; i < syncobjs->size(); ++i) {
				if (points.empty())
					(*syncobjs)[i]->replaceFences({});
				else
					(*syncobjs)[i]->addPoint(points[i], {});
			}
			resp.set_error(managarm::fs::Errors::SUCCESS);
		}

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjQueryRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble preamble,
		drm_core::File *self
	) {
		auto tail = co_await dispatchTail(req, conversation, preamble);
		if (!tail)
			co_return std::unexpected{tail.error()};
		logBragiRequest(req);
		managarm::fs::DrmIoctlSyncobjQueryReply resp;

		std::vector<uint64_t> points;
		if (!self->_device->getSyncobjSupport()) {
			resp.set_error(managarm::fs::Errors::NOT_SUPPORTED);
		} else if ((req.flags() & ~DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) || req.handles().empty()) {
			resp.set_error(managarm::fs::Errors::ILLEGAL_ARGUMENT);
		} else if (auto syncobjs = resolveSyncobjHandles(self, req.handles()); !syncobjs) {
			resp.set_error(managarm::fs::Errors::FILE_NOT_FOUND);
		} else {
			for (auto &syncobj : *syncobjs)
				points.push_back(syncobj->query(req.flags() & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED));
			resp.set_error(managarm::fs::Errors::SUCCESS);
		}

		auto [send_resp, send_points] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{}),
			helix_ng::sendBuffer(points.data(), points.size() * sizeof(uint64_t))
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		FRG_CO_TRY(checkClientIpc(send_points.error()));
		logBragiReply(resp);
		co_return {};
	}

	async::result<std::expected<void, DispatchError>> operator() (
		managarm::fs::DrmIoctlSyncobjTransferRequest &&req,
		helix::BorrowedDescriptor conversation,
		bragi::preamble,
		drm_core::File *self
	) {
		logBragiRequest(req);

		if (!self->_device->getSyncobjSupport()) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjTransferReply>(conversation,
					managarm::fs::Errors::NOT_SUPPORTED));
			co_return {};
		}
		if (req.flags() & ~DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjTransferReply>(conversation,
					managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}

		auto src = self->resolveSyncobjHandle(req.src_handle());
		auto dst = self->resolveSyncobjHandle(req.dst_handle());
		if (!src || !dst) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjTransferReply>(conversation,
					managarm::fs::Errors::FILE_NOT_FOUND));
			co_return {};
		}

		auto fences = src->findFences(req.src_point());
		while (!fences && (req.flags() & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) {
			co_await src->waitSubmitted(req.src_point());
			fences = src->findFences(req.src_point());
		}
		if (!fences) {
			FRG_CO_TRY(co_await sendError<managarm::fs::DrmIoctlSyncobjTransferReply>(conversation,
					managarm::fs::Errors::ILLEGAL_ARGUMENT));
			co_return {};
		}

		dst->submit(req.dst_point(), std::move(*fences));

		managarm::fs::DrmIoctlSyncobjTransferReply resp;
		resp.set_error(managarm::fs::Errors::SUCCESS);

		auto [send_resp] = co_await helix_ng::exchangeMsgs(conversation,
			helix_ng::sendBragiHeadOnly(resp, frg::stl_allocator{})
		);
		FRG_CO_TRY(checkClientIpc(send_resp.error()));
		logBragiReply(resp);
		co_return {};
	}
};

namespace {

template<typename ...Messages>
struct IoctlRequests {
	static bool contains(uint32_t id) {
		return ((id == bragi::message_id<Messages>) || ...);
	}

	template<typename Visitor>
	static async::result<std::expected<void, DispatchError>>
	dispatch(helix::BorrowedLane conversation, helix_ng::RecvInlineResult msg,
			Visitor &visitor, drm_core::File *self) {
		co_return co_await dispatchRequest<Messages...>(conversation, std::move(msg), visitor, self);
	}
};

// Requests that core/drm handles itself, independently of the driver.
using CoreIoctlRequests = IoctlRequests<
	managarm::fs::DrmIoctlVersionRequest,
	managarm::fs::DrmIoctlGetCapRequest,
	managarm::fs::DrmIoctlGetResourcesRequest,
	managarm::fs::DrmIoctlGetConnectorRequest,
	managarm::fs::DrmIoctlGetEncoderRequest,
	managarm::fs::DrmIoctlGetPlaneRequest,
	managarm::fs::DrmIoctlCreateDumbRequest,
	managarm::fs::DrmIoctlGetFb2Request,
	managarm::fs::DrmIoctlAddFbRequest,
	managarm::fs::DrmIoctlRmFbRequest,
	managarm::fs::DrmIoctlMapDumbRequest,
	managarm::fs::DrmIoctlGetCrtcRequest,
	managarm::fs::DrmIoctlSetCrtcRequest,
	managarm::fs::DrmIoctlPageFlipRequest,
	managarm::fs::DrmIoctlDirtyFbRequest,
	managarm::fs::DrmIoctlCursorRequest,
	managarm::fs::DrmIoctlCursor2Request,
	managarm::fs::DrmIoctlDestroyDumbRequest,
	managarm::fs::DrmIoctlSetClientCapRequest,
	managarm::fs::DrmIoctlObjGetPropertiesRequest,
	managarm::fs::DrmIoctlGetPropertyRequest,
	managarm::fs::DrmIoctlSetPropertyRequest,
	managarm::fs::DrmIoctlGetPlaneResourcesRequest,
	managarm::fs::DrmIoctlGetPropBlobRequest,
	managarm::fs::DrmIoctlCreatePropBlobRequest,
	managarm::fs::DrmIoctlDestroyPropBlobRequest,
	managarm::fs::DrmIoctlAtomicRequest,
	managarm::fs::DrmIoctlPrimeHandleToFdRequest,
	managarm::fs::DrmIoctlPrimeFdToHandleRequest,
	managarm::fs::DrmIoctlGemCloseRequest,
	managarm::fs::DrmIoctlSyncobjCreateRequest,
	managarm::fs::DrmIoctlSyncobjDestroyRequest,
	managarm::fs::DrmIoctlSyncobjHandleToFdRequest,
	managarm::fs::DrmIoctlSyncobjFdToHandleRequest,
	managarm::fs::DrmIoctlSyncobjWaitRequest,
	managarm::fs::DrmIoctlSyncobjResetRequest,
	managarm::fs::DrmIoctlSyncobjSignalRequest,
	managarm::fs::DrmIoctlSyncobjQueryRequest,
	managarm::fs::DrmIoctlSyncobjTransferRequest
>;

} // namespace

async::result<void>
drm_core::File::ioctl(void *object, uint32_t id, helix_ng::RecvInlineResult msg,
		helix::UniqueLane conversation) {
	if(!ostContext.isInitialized())
		co_await ostContext.create();

	auto self = static_cast<drm_core::File *>(object);

	if (!CoreIoctlRequests::contains(id)) {
		co_await self->_device->driverIoctl(*self, id, std::move(msg), std::move(conversation));
		co_return;
	}

	HandleIoctl visitor{id};

	(void)co_await CoreIoctlRequests::dispatch(conversation, std::move(msg), visitor, self);
}
