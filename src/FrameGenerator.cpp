#include "FrameGenerator.h"
#include "Log.h"
#include "MfgKernels.h"
#include "MfgPort/Cuda/cuda_route.h"
#include "Plugin.h"
#include "Util.h"

#include <DirectXMath.h>

#include <cmath>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace DirectX;

namespace
{
	// The optional fatbin is built from src/MfgPort/Cuda/xefg_cuda_layers.cu when CudaRoot is set.
	// Its absence is not an error: XeFG keeps running the DXIL/DP4a programs.
	std::vector<unsigned char> LoadCudaFatbin(const std::filesystem::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		if (!file)
			return {};

		std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(file)), {});
		if (file.bad() || bytes.empty() || bytes.size() > 16 * 1024 * 1024)
			return {};

		return bytes;
	}

	void CudaRouteLog(const char* stage, const std::string& fields) noexcept
	{
		try
		{
			Log::Info("{} {}", stage, fields);
		}
		catch (...)
		{
		}
	}
} // namespace

// States of the DLSSG resources when EvaluateFeature is called (same as dlssg-to-fsr3 assumes)
constexpr auto BackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto InputState = D3D12_RESOURCE_STATE_COPY_DEST; // depth, mvecs, hudless
constexpr auto OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

// What XeFG wants for its inputs, our copies always rest in this state
constexpr auto XeFGInputState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

// XeFG's own XMX network, shipped in libxess_fg.dll. XeFG only picks it on Intel GPUs whose driver reports XMX
constexpr int32_t XeFGXmxModel = 17;

// The raw DXGI_FORMAT number says nothing in a log, the games' formats are worth naming
static const char* FormatName(DXGI_FORMAT format)
{
	switch (format)
	{
	case DXGI_FORMAT_R8G8B8A8_UNORM:
		return "R8G8B8A8_UNORM";
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return "R8G8B8A8_UNORM_SRGB";
	case DXGI_FORMAT_B8G8R8A8_UNORM:
		return "B8G8R8A8_UNORM";
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return "B8G8R8A8_UNORM_SRGB";
	case DXGI_FORMAT_R10G10B10A2_UNORM:
		return "R10G10B10A2_UNORM";
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		return "R16G16B16A16_FLOAT";
	default:
		return "unknown format";
	}
}

// XeFG's HDR support is R10G10B10A2_UNORM in HDR10 / BT.2100 only, scRGB (FP16) is rejected. A resource doesn't
// carry its color space, so the format is the only hint there is: FP16 on a swap chain means scRGB HDR in practice
static const char* HdrDescription(DXGI_FORMAT format)
{
	switch (format)
	{
	case DXGI_FORMAT_R10G10B10A2_UNORM:
		return "HDR10 / BT.2100";
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		return "scRGB, not supported by XeFG";
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return "SDR";
	default:
		return "unknown color space";
	}
}

// XeFG stock network. libxess_fg.dll does not ship its multi frame variant (16), which Init would switch to for
// more than one generated frame, so it gets forced. The XMX port publishes 16, and then Init loads the cheaper MFG
// model: one optical flow field for the whole batch instead of one per generated frame

FrameGenerator::Context::~Context()
{
	if (handle)
	{
		if (auto result = XeFG::Destroy(handle); result != XEFGD_RESULT_SUCCESS)
			Log::Warn("XeFG Destroy error: {}", result);
	}
}

static void XeFGLogCallback(const char* message, xefgd_logging_level_t level, void*)
{
	switch (level)
	{
	case XEFGD_LOGGING_LEVEL_ERROR:
		Log::Error("XeFG: {}", message);
		break;
	case XEFGD_LOGGING_LEVEL_WARNING:
		Log::Warn("XeFG: {}", message);
		break;
	default:
		Log::Info("XeFG: {}", message);
		break;
	}
}

static ComPtr<ID3D12Resource> CreateTexture(ID3D12Device* device, D3D12_RESOURCE_DESC desc,
	D3D12_RESOURCE_STATES state, const wchar_t* name, const char* purpose)
{
	ComPtr<ID3D12Resource> texture;
	D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };

	if (HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
		IID_PPV_ARGS(&texture));
		FAILED(hr))
	{
		// The desc is built from the game's resource, so it has to be in the message to identify the culprit
		Log::Error("CreateCommittedResource error: {:X} for {}, {}x{}x{}, mips {}, format {}, flags {:X}, layout {}, samples {}/{}",
			(uint32_t)hr, purpose, desc.Width, desc.Height, desc.DepthOrArraySize, desc.MipLevels,
			(uint32_t)desc.Format, (uint32_t)desc.Flags, (uint32_t)desc.Layout, desc.SampleDesc.Count,
			desc.SampleDesc.Quality);
		return nullptr;
	}

	texture->SetName(name);
	return texture;
}

// Depth copies become plain color textures where the format allows, anything can read those through SRVs
static void MakeReadableDepth(D3D12_RESOURCE_DESC& desc)
{
	switch (desc.Format)
	{
	case DXGI_FORMAT_R32_TYPELESS:
	case DXGI_FORMAT_D32_FLOAT:
	case DXGI_FORMAT_R16_TYPELESS:
	case DXGI_FORMAT_D16_UNORM:
		desc.Format = TypedFormat(desc.Format);
		desc.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		break;
	default:
		break;
	}
}

static bool SameTextureShape(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
	return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
		a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels &&
		a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality;
}

static bool SameTextureDescription(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
	return SameTextureShape(a, b) && a.Format == b.Format && a.Layout == b.Layout && a.Flags == b.Flags;
}

// Prepare a private texture that XeFG can read after the caller reuses its input.
bool FrameGenerator::PrepareCapture(D3D12_RESOURCE_DESC desc, CapturedInput& input, const char* purpose, bool isDepth)
{
	// The copy only ever rests in XeFGInputState and gets read through an SRV, so none of the source's flags are
	// needed. Inheriting them can make CreateCommittedResource reject the desc: ALLOW_CROSS_ADAPTER needs a cross
	// adapter heap, ALLOW_SIMULTANEOUS_ACCESS can't be combined with a depth resource, and ALLOW_UNORDERED_ACCESS
	// can't be used with MSAA. A non committed layout (row major, 64KB swizzle) can be rejected the same way.
	desc.Flags &= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

	if (isDepth)
		MakeReadableDepth(desc);

	if (input.texture && !SameTextureDescription(input.desc, desc))
	{
		// The old one can still be in use by the GPU
		DeferredDestroy::Add(std::make_shared<ComPtr<ID3D12Resource>>(std::move(input.texture)));
	}

	if (!input.texture)
		input.texture = CreateTexture(device.Get(), desc, XeFGInputState, L"dlssg-to-xefg input copy", purpose);

	if (!input.texture)
		return false;

	input.desc = desc;
	return true;
}

struct InputCopy
{
	ID3D12Resource* source;
	ID3D12Resource* destination;
	D3D12_RESOURCE_STATES sourceState;
};

// Capture back buffer, depth, motion, and optional HUD-less color with two barrier calls.
static bool CopyInputs(ID3D12GraphicsCommandList* cmdList, const std::array<InputCopy, 4>& inputs, size_t count)
{
	std::array<D3D12_RESOURCE_BARRIER, 8> barriers{};
	UINT barrierCount = 0;
	for (size_t i = 0; i < count; ++i)
	{
		const auto& input = inputs[i];
		const auto prior = std::find_if(inputs.begin(), inputs.begin() + i,
			[&input](const InputCopy& copy) { return copy.source == input.source; });
		if (prior == inputs.begin() + i)
			barriers[barrierCount++] = Transition(input.source, input.sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
		else if (prior->sourceState != input.sourceState)
			return false;

		barriers[barrierCount++] = Transition(input.destination, XeFGInputState, D3D12_RESOURCE_STATE_COPY_DEST);
	}

	cmdList->ResourceBarrier(barrierCount, barriers.data());
	for (size_t i = 0; i < count; ++i)
		cmdList->CopyResource(inputs[i].destination, inputs[i].source);
	for (UINT i = 0; i < barrierCount; ++i)
		std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
	cmdList->ResourceBarrier(barrierCount, barriers.data());
	return true;
}

static xefgd_resource_t Subrect(const NGXParameter& params, const D3D12_RESOURCE_DESC& desc,
	const char* baseX, const char* baseY, const char* width, const char* height)
{
	xefgd_resource_t subrect{};
	subrect.base = { params.GetOr<uint32_t>(baseX, 0), params.GetOr<uint32_t>(baseY, 0) };
	subrect.size = { params.GetOr<uint32_t>(width, 0), params.GetOr<uint32_t>(height, 0) };

	if (subrect.size.x == 0 || subrect.size.y == 0)
	{
		subrect.base = {};
		subrect.size = { (uint32_t)desc.Width, desc.Height };
	}

	return subrect;
}

static bool RegionFits(const xefgd_resource_t& region, const D3D12_RESOURCE_DESC& desc)
{
	return region.size.x != 0 && region.size.y != 0 &&
		uint64_t{ region.base.x } + region.size.x <= desc.Width &&
		uint64_t{ region.base.y } + region.size.y <= desc.Height;
}

static bool SameRegion(const xefgd_resource_t& previous, const xefgd_resource_t& current)
{
	return previous.base.x == current.base.x && previous.base.y == current.base.y &&
		previous.size.x == current.size.x && previous.size.y == current.size.y;
}

static void LogRegion(const char* name, const xefgd_resource_t& region, const D3D12_RESOURCE_DESC& desc)
{
	Log::Info("FG input {}: texture={}x{} format={} region=({}, {}) {}x{}", name, desc.Width, desc.Height,
		static_cast<uint32_t>(desc.Format), region.base.x, region.base.y, region.size.x, region.size.y);
}

static XMFLOAT3 GetVector(const NGXParameter& params, const char* x, const char* y, const char* z)
{
	return { params.GetOr(x, 0.0f), params.GetOr(y, 0.0f), params.GetOr(z, 0.0f) };
}

// XeFG's scene change detection uses the forward axis
static void GetViewMatrix(const NGXParameter& params, float* out)
{
	const XMFLOAT3 pos = GetVector(params, "DLSSG.CameraPosX", "DLSSG.CameraPosY", "DLSSG.CameraPosZ");
	const XMFLOAT3 right = GetVector(params, "DLSSG.CameraRightX", "DLSSG.CameraRightY", "DLSSG.CameraRightZ");
	const XMFLOAT3 up = GetVector(params, "DLSSG.CameraUpX", "DLSSG.CameraUpY", "DLSSG.CameraUpZ");
	const XMFLOAT3 forward = GetVector(params, "DLSSG.CameraFwdX", "DLSSG.CameraFwdY", "DLSSG.CameraFwdZ");

	// All zero disables XeFG's scene change detection
	if (forward.x == 0.0f && forward.y == 0.0f && forward.z == 0.0f)
		return;

	XMVECTOR p = XMLoadFloat3(&pos);
	XMMATRIX view = { XMVectorSet(right.x, up.x, forward.x, 0.0f), XMVectorSet(right.y, up.y, forward.y, 0.0f),
					  XMVectorSet(right.z, up.z, forward.z, 0.0f),
					  XMVectorSet(-XMVectorGetX(XMVector3Dot(p, XMLoadFloat3(&right))),
								  -XMVectorGetX(XMVector3Dot(p, XMLoadFloat3(&up))),
								  -XMVectorGetX(XMVector3Dot(p, XMLoadFloat3(&forward))), 1.0f) };

	memcpy(out, view.r, sizeof(view));
}

// Near/far/fov from a perspective view to clip matrix, dlssg-to-fsr3's approach. Near and far come out in depth
// buffer order
static bool CameraFromViewToClip(const NGXParameter& params, float& cameraNear, float& cameraFar, float& fov)
{
	float(*viewToClip)[4] = nullptr;
	params.Get("DLSSG.CameraViewToClip", reinterpret_cast<void**>(&viewToClip));

	if (params.GetOr<uint32_t>("DLSSG.OrthoProjection", 0) || !viewToClip)
		return false;

	// Some games (RTX Remix ones) pass zero or identity
	float m[4][4] = {};
	if (memcmp(viewToClip, m, sizeof(m)) == 0)
		return false;

	m[0][0] = m[1][1] = m[2][2] = m[3][3] = 1.0f;
	if (memcmp(viewToClip, m, sizeof(m)) == 0)
		return false;

	const double b = viewToClip[1][1];
	const double c = viewToClip[2][2];
	const double d = viewToClip[3][2];
	const double e = viewToClip[2][3];

	if (e < 0.0)
	{
		cameraNear = (float)(c == 0.0 ? 0.0 : d / c);
		cameraFar = (float)(d / (c + 1.0));
	}
	else
	{
		cameraNear = (float)(c == 0.0 ? 0.0 : -d / c);
		cameraFar = (float)(-d / (c - 1.0));
	}

	fov = (float)(2.0 * std::atan(1.0 / b));

	return cameraNear >= 0.0f && cameraFar >= 0.0f;
}

// Unreal's executables live in Binaries\<platform> and end with -Shipping
static bool IsUnrealEngine()
{
	static const bool isUnreal = []
		{
			wchar_t path[MAX_PATH]{};
			GetModuleFileNameW(nullptr, path, MAX_PATH);
			_wcslwr_s(path);

			std::wstring_view exe = path;
			return exe.find(L"\\binaries\\win64\\") != exe.npos || exe.find(L"\\binaries\\wingdk\\") != exe.npos ||
				exe.ends_with(L"-shipping.exe");
		}();

	return isUnreal;
}

// Left handed perspective matrix (row vectors) matching the depth buffer: inverted depth swaps near and far,
// cameraFar == 0 means an infinite far plane
static void GetProjectionMatrix(const NGXParameter& params, bool depthInverted, float aspectRatio, float* out)
{
	float cameraNear = 0.0f;
	float cameraFar = 0.0f;
	float fov = 0.0f;

	// Unreal doesn't pass a correct CameraViewToClip, its separate camera values are fine
	if (!IsUnrealEngine() && CameraFromViewToClip(params, cameraNear, cameraFar, fov))
	{
		if (depthInverted)
			std::swap(cameraNear, cameraFar);
	}
	else
	{
		cameraNear = params.GetOr("DLSSG.CameraNear", 0.0f);
		cameraFar = params.GetOr("DLSSG.CameraFar", 0.0f);
		fov = params.GetOr("DLSSG.CameraFOV", 0.0f);

		// Some games pass degrees, some radians
		if (fov > 10.0f)
			fov *= std::numbers::pi_v<float> / 180.0f;
	}

	if (float paramAspectRatio = params.GetOr("DLSSG.CameraAspectRatio", 0.0f); paramAspectRatio > 0.0f)
		aspectRatio = paramAspectRatio;

	if (cameraNear <= 0.0f || cameraFar < 0.0f || fov <= 0.0f || aspectRatio <= 0.0f)
		return;

	const bool infinite = cameraFar == 0.0f;
	const float h = 1.0f / std::tan(fov * 0.5f);
	const float w = h / aspectRatio;

	// z_ndc = (a * z + b) / z
	float a;
	float b;

	if (infinite)
	{
		a = depthInverted ? 0.0f : 1.0f;
		b = depthInverted ? cameraNear : -cameraNear;
	}
	else
	{
		if (XMScalarNearEqual(cameraNear, cameraFar, 0.00001f))
			cameraFar++;

		const float range = cameraFar - cameraNear;
		a = depthInverted ? -cameraNear / range : cameraFar / range;
		b = depthInverted ? cameraNear * cameraFar / range : -cameraNear * cameraFar / range;
	}

	const float projection[16] = { w, 0, 0, 0, 0, h, 0, 0, 0, 0, a, 1, 0, 0, b, 0 };
	memcpy(out, projection, sizeof(projection));
}

// The ported XMX MFG model is XeFG's XMX network. Without the program set XeFG keeps its default DP4a model.
static bool PortAvailable()
{
	static const bool available = []
		{
			const bool installed = MfgKernels::Install(XeFG::Module());
			Log::Info("Ported XMX MFG model available: {}", installed);
			return installed;
		}();

	return available;
}

// XeFG's own XMX check decides: a context with no override picks the XMX network only on Intel GPUs whose driver
// reports XMX. Probed once for the first device, before the first override, and kept for the menu's support state.
static int32_t NativeModel(ID3D12Device* device)
{
	static const int32_t model = [device]
		{
			const int32_t picked = XeFG::AutoModel(device);

			Plugin::xmxSupport = picked == XeFGXmxModel ? Plugin::XmxSupport::Supported : Plugin::XmxSupport::Unsupported;
			Log::Info("XeFG model: {}", picked);
			return picked;
		}();

	return model;
}

// Probes the GPU once, as early as a device is available: XeFG's own XMX network first, then the ported model and its
// CUDA tensor-core route. The menu uses the flags to grey out paths that would fail, and the first context no longer
// runs these checks. A later different device keeps the first device's answer, same as the native model probe.
void FrameGenerator::ProbeSupport(ID3D12Device* device)
{
	if (!device)
		return;

	static std::once_flag once;
	std::call_once(once, [device]
		{
			const int32_t native = NativeModel(device);

			// XeFG's own XMX network works here; the port and its CUDA route are only needed when it doesn't.
			if (native == XeFGXmxModel)
			{
				Plugin::cudaSupport = Plugin::CudaSupport::Unsupported;
				Log::Info("XeFG native XMX network available, CUDA route not applicable");
				return;
			}

			// Publishing the ported model patches libxess_fg.dll process wide. It's installed even when another path
			// is selected, so the menu knows whether CUDA is available and switching paths needs no new context.
			const bool mfgModel = MfgKernels::Install(XeFG::Module());
			Plugin::cudaSupport = Plugin::CudaSupport::Unsupported;

			if (!mfgModel)
			{
				Log::Info("Tensor-core route skipped: the ported MFG model is not available");
				return;
			}

			wchar_t tensorCores[16]{};
			const DWORD tensorCoresLength = GetEnvironmentVariableW(L"XEFG_TENSOR_CORES", tensorCores, 16);

			if (tensorCoresLength && tensorCoresLength < 16 && (tensorCores[0] == L'0'
				|| _wcsicmp(tensorCores, L"off") == 0 || _wcsicmp(tensorCores, L"false") == 0))
			{
				Log::Info("Tensor-core route disabled by XEFG_TENSOR_CORES");
				return;
			}

			static std::once_flag cudaLogOnce;
			std::call_once(cudaLogOnce, [] { xefg_cuda::SetLog(CudaRouteLog); });

			const auto fatbin = LoadCudaFatbin(MfgKernels::ProgramsDirectory() / L"xefg_cuda_layers.fatbin");
			std::string reason;
			if (xefg_cuda::Install(device, XeFG::Module(), fatbin, reason))
			{
				Plugin::cudaSupport = Plugin::CudaSupport::Supported;
				// The route's hooks stay installed, but only a context that selects CUDA turns Dispatch replacement on
				xefg_cuda::SetEnabled(false);
			}
			else
				Log::Info("Tensor-core route inactive: {}", reason);
		});
}

static int32_t PickModel(ID3D12Device* device)
{
	const int32_t native = NativeModel(device);

	switch (Plugin::options.path.load())
	{
	case Plugin::Path::Fallback:
		return MfgKernels::Dp4aModel;
	case Plugin::Path::XmxNative:
		if (native == XeFGXmxModel)
			return XeFGXmxModel;

		// Unsupported, the CUDA / ported defaults below, the same as an unsupported CUDA choice
		break;
	case Plugin::Path::Cuda:
	case Plugin::Path::XmxPort:
		break;
	}

	return PortAvailable() ? MfgKernels::MfgModel : MfgKernels::Dp4aModel;
}

// The ported model runs on the CUDA tensor-core route when that's the selected path, otherwise on DXIL. XeFG's own
// XMX network doesn't need the port at all.
static bool UseCuda(int32_t model)
{
	if (model != MfgKernels::MfgModel)
		return false;

	const auto path = Plugin::options.path.load();
	return path == Plugin::Path::Cuda || path == Plugin::Path::XmxNative;
}

static Plugin::Network CurrentNetwork(int32_t model)
{
	if (model == XeFGXmxModel)
		return Plugin::Network::XmxNative;

	if (model != MfgKernels::MfgModel)
		return Plugin::Network::Fallback;

	return xefg_cuda::Enabled() ? Plugin::Network::Cuda : Plugin::Network::XmxPort;
}

bool FrameGenerator::CreateContext()
{
	// Usually already done at NGX Init. Kept as a fallback when the game never called Init with a device.
	ProbeSupport(device.Get());

	auto newContext = std::make_shared<Context>();

	// Publishing the ported model patches libxess_fg.dll process wide, so it runs before the first context. The probe
	// already installed it when XeFG's own XMX network isn't available; this also covers a port path chosen later.
	const bool mfgModel = settings.model != XeFGXmxModel && MfgKernels::Install(XeFG::Module());

	if (!mfgModel && settings.model != XeFGXmxModel)
	{
		// The route runs the ported model, so without the port there's nothing for it to launch
		Log::Info("Tensor-core route skipped: the ported MFG model is not available");
	}

	xefg_cuda::SetEnabled(UseCuda(settings.model));

	// Process wide, they also affect other XeFG contexts. Must happen before the context picks its model
	XeFG::SetMaxInterpolatedFrames(MaxFrames);
	XeFG::OverrideModel(settings.model);

	if (auto result = XeFG::CreateContext(device.Get(), &newContext->handle); result != XEFGD_RESULT_SUCCESS)
	{
		Log::Error("XeFG CreateContext error: {}", result);
		return false;
	}

	XeFG::SetLoggingCallback(newContext->handle, XEFGD_LOGGING_LEVEL_INFO, XeFGLogCallback);

	xefgd_init_params_t initParams{};
	initParams.outputResolution = { settings.width, settings.height };
	initParams.backBufferFormat = settings.format;
	initParams.initFlags = settings.initFlags;
	initParams.maxInterpolatedFrames = MaxFrames;
	initParams.uiMode = settings.uiMode;

	Log::Info("Creating XeFG context: {}x{}, format: {}, flags: {:X}, ui mode: {}, model: {}", settings.width,
		settings.height, (uint32_t)settings.format, settings.initFlags, settings.uiMode, settings.model);

	if (auto result = XeFG::Init(newContext->handle, initParams); result != XEFGD_RESULT_SUCCESS)
	{
		Log::Error("XeFG Init error: {}", result);
		return false;
	}

	context = std::move(newContext);

	routeLaunches = xefg_cuda::Snapshot().launches;
	routeFrames = 0;
	routeReported = false;
	return true;
}

void FrameGenerator::CaptureRealFrame(ID3D12GraphicsCommandList* cmdList, const NGXParameter& params,
	ID3D12Resource* backbuffer, const D3D12_RESOURCE_DESC& outputDesc)
{
	static bool warnedCameraMotion = false;
	if (params.GetOr<uint32_t>("DLSSG.CameraMotionIncluded", 1) == 0 && !std::exchange(warnedCameraMotion, true))
		Log::Warn("DLSSG.CameraMotionIncluded is 0, the camera's motion is missing from the motion vectors");

	const bool useHudless = Plugin::options.hudlessUi;
	auto hudless = useHudless ? params.GetOr<ID3D12Resource*>("DLSSG.HUDLess", nullptr) : nullptr;
	// A back buffer alias still contains the HUD, so it cannot be used as clean scene color.
	if (hudless == backbuffer)
		hudless = nullptr;

	auto depth = params.GetOr<ID3D12Resource*>("DLSSG.Depth", nullptr);
	auto mvecs = params.GetOr<ID3D12Resource*>("DLSSG.MVecs", nullptr);

	const bool depthInverted = params.GetOr<uint32_t>("DLSSG.DepthInverted", 0) != 0;

	const auto backbufferDesc = backbuffer->GetDesc();
	const auto depthDesc = depth->GetDesc();
	const auto motionDesc = mvecs->GetDesc();
	const auto hudlessDesc = hudless ? hudless->GetDesc() : D3D12_RESOURCE_DESC{};
	const auto backbufferFormat = TypedFormat(backbufferDesc.Format);
	const auto hudlessFormat = TypedFormat(hudlessDesc.Format);
	const auto backbufferRegion = Subrect(params, backbufferDesc,
		"DLSSG.BackbufferSubrectBaseX", "DLSSG.BackbufferSubrectBaseY",
		"DLSSG.BackbufferSubrectWidth", "DLSSG.BackbufferSubrectHeight");
	xefgd_resource_t hudlessRegion{};
	if (hudless)
		hudlessRegion = Subrect(params, hudlessDesc,
			"DLSSG.HUDLessSubrectBaseX", "DLSSG.HUDLessSubrectBaseY",
			"DLSSG.HUDLessSubrectWidth", "DLSSG.HUDLessSubrectHeight");

	const bool usableHudless = hudless && hudlessFormat == backbufferFormat &&
		RegionFits(hudlessRegion, hudlessDesc) &&
		hudlessRegion.size.x == backbufferRegion.size.x && hudlessRegion.size.y == backbufferRegion.size.y;
	const auto observedUiMode = usableHudless ? XEFGD_UI_MODE_BACKBUFFER_HUDLESS : XEFGD_UI_MODE_AUTO;

	Settings wanted;
	wanted.width = (uint32_t)outputDesc.Width;
	wanted.height = outputDesc.Height;
	wanted.format = TypedFormat(outputDesc.Format);
	wanted.initFlags = (depthInverted ? XEFGD_INIT_FLAG_INVERTED_DEPTH : 0) |
		(params.GetOr<uint32_t>("DLSSG.MvecJittered", 0) ? XEFGD_INIT_FLAG_JITTERED_MV : 0);
	wanted.uiMode = observedUiMode;
	wanted.model = PickModel(device.Get());

	// Games can omit or replace one HUD-less tag during a transition. Hold the existing
	// context for two such batches so an isolated bad tag doesn't recreate it.
	if (!useHudless || (!context && !createFailed) || observedUiMode == settings.uiMode)
		hudlessChangeFrames = 0;
	else
	{
		hudlessChangeFrames = std::min(hudlessChangeFrames + 1, 3u);
		if (hudlessChangeFrames < 3)
			wanted.uiMode = settings.uiMode;
	}

	if (wanted.uiMode == XEFGD_UI_MODE_BACKBUFFER_HUDLESS && !usableHudless)
	{
		++timing.hudlessMisses;
		DiscardPair();
		return;
	}

	// The menu path can change without a context change: XMX Port and CUDA both run the ported model (16), only the
	// route that executes its programs differs. Log the switch, and say whether it took effect below
	const auto path = Plugin::options.path.load();
	const bool pathChanged = (int32_t)path != loggedPath;

	if (pathChanged)
	{
		loggedPath = (int32_t)path;
		Log::Info("Network path: {}, model {}", Plugin::PathName(path), wanted.model);

		// A switch can retry a context that failed to start
		createFailed = false;
	}

	if (wanted != settings || (!context && !createFailed))
	{
		// Repeated changes can leave several 4K contexts pending cleanup at once.
		const auto now = Clock::now();
		const auto oldest = contextAttempts[nextContextAttempt];
		if (oldest != Clock::time_point{} && now - oldest < std::chrono::seconds(2))
		{
			++timing.deferredContexts;
			DiscardPair();
			return;
		}
		contextAttempts[nextContextAttempt] = now;
		nextContextAttempt = (nextContextAttempt + 1) % contextAttempts.size();
	}

	if (wanted != settings)
	{
		if (wanted.uiMode != settings.uiMode)
			hudlessChangeFrames = 0;

		// Logged whenever the formats change, they decide whether XeFG's HDR path can work at all: HDR10 is
		// R10G10B10A2_UNORM, scRGB is FP16 and unsupported, and the HDR inputs must all share one format
		const auto describe = [](const char* name, DXGI_FORMAT format)
			{
				if (format == DXGI_FORMAT_UNKNOWN)
					return std::format("{}: none", name);

				return std::format("{}: {} ({}, {})", name, FormatName(format), (uint32_t)format, HdrDescription(format));
			};

		Log::Info("HDR formats, {}; {}; {}", describe("back buffer", backbufferFormat), describe("HUD-less", hudlessFormat),
			describe("output", wanted.format));
		if (hudless && !usableHudless)
			Log::Warn("HUD-less texture ignored: format or active area differs from the back buffer");

		if (backbufferFormat == DXGI_FORMAT_R16G16B16A16_FLOAT)
			Log::Warn("FP16 (R16G16B16A16_FLOAT) is scRGB HDR, which XeFG doesn't support. Use HDR10 "
				"(R10G10B10A2_UNORM) or turn HDR off, otherwise frame generation can fail or show wrong colors");

		settings = wanted;
		createFailed = false;

		if (context)
			DeferredDestroy::Add(std::move(context));
	}

	if (!context && !createFailed)
		createFailed = !CreateContext();

	if (!context)
		return;

	xefg_cuda::SetEnabled(UseCuda(settings.model));
	XeFG::SetDebugLines(Plugin::options.debugLines);

	// After CreateContext: before it, the route has not been installed yet
	if (pathChanged && path == Plugin::Path::Cuda)
	{
		const auto route = xefg_cuda::Snapshot();

		if (route.state != xefg_cuda::State::Active)
			Log::Warn("CUDA path selected, but the tensor-core route is unavailable ({}), the DXIL port runs instead",
				route.reason.empty() ? std::string("not installed") : route.reason);
	}

	if (pathChanged && UseCuda(settings.model))
	{
		routeLaunches = xefg_cuda::Snapshot().launches;
		routeFrames = 0;
		routeReported = false;
	}

	context->current ^= 1;
	auto& frame = context->frames[context->current];
	auto& previous = context->frames[context->current ^ 1];

	const bool captureHudless = settings.uiMode == XEFGD_UI_MODE_BACKBUFFER_HUDLESS;

	auto& data = frame.data;
	data = {};

	data.backBuffer = backbufferRegion;
	data.depth = Subrect(params, depthDesc,
		"DLSSG.DepthSubrectBaseX", "DLSSG.DepthSubrectBaseY",
		"DLSSG.DepthSubrectWidth", "DLSSG.DepthSubrectHeight");
	data.motionVectors = Subrect(params, motionDesc,
		"DLSSG.MVecsSubrectBaseX", "DLSSG.MVecsSubrectBaseY",
		"DLSSG.MVecsSubrectWidth", "DLSSG.MVecsSubrectHeight");

	if (captureHudless)
		data.hudlessColor = hudlessRegion;

	// The outputs are full size, XeFG writes its region at the back buffer's offset to keep letterboxing aligned
	std::ranges::fill(context->outputBases, data.backBuffer.base);

	GetViewMatrix(params, data.viewMatrix);
	GetProjectionMatrix(params, depthInverted, (float)settings.width / (float)settings.height,
		data.projectionMatrix);

	data.outputResolution[0] = (float)settings.width;
	data.outputResolution[1] = (float)settings.height;
	data.jitterOffset[0] = params.GetOr("DLSSG.JitterOffsetX", 0.0f);
	data.jitterOffset[1] = params.GetOr("DLSSG.JitterOffsetY", 0.0f);

	// Unlike Streamline's constant, the NGX parameter already converts to pixels
	const float scaleX = params.GetOr("DLSSG.MvecScaleX", 1.0f);
	const float scaleY = params.GetOr("DLSSG.MvecScaleY", 1.0f);
	data.motionVectorScale[0] = scaleX == 0.0f ? 1.0f : scaleX;
	data.motionVectorScale[1] = scaleY == 0.0f ? 1.0f : scaleY;

	const bool reset = params.GetOr<uint32_t>("DLSSG.Reset", 0) != 0;
	data.resetHistory = reset;

	const bool validMetadata = std::isfinite(scaleX) && std::isfinite(scaleY) &&
		std::isfinite(data.jitterOffset[0]) && std::isfinite(data.jitterOffset[1]) &&
		RegionFits(data.backBuffer, backbufferDesc) && RegionFits(data.backBuffer, outputDesc) &&
		RegionFits(data.depth, depthDesc) && RegionFits(data.motionVectors, motionDesc) &&
		(!captureHudless || usableHudless);
	bool validInputs = false;
	if (validMetadata &&
		PrepareCapture(backbufferDesc, frame.backbuffer, "Backbuffer") &&
		PrepareCapture(depthDesc, frame.depth, "Depth copy", true) &&
		PrepareCapture(motionDesc, frame.mvecs, "MVecs copy") &&
		(!captureHudless || PrepareCapture(hudlessDesc, frame.hudless, "HUDLess copy")))
	{
		const std::array<InputCopy, 4> inputs{{
			{ backbuffer, frame.backbuffer.texture.Get(), BackbufferState },
			{ depth, frame.depth.texture.Get(), InputState },
			{ mvecs, frame.mvecs.texture.Get(), InputState },
			{ hudless, frame.hudless.texture.Get(), InputState },
		}};
		validInputs = CopyInputs(cmdList, inputs, captureHudless ? inputs.size() : inputs.size() - 1);
	}
	// Periodic snapshots are useful when visual artifacts do not trigger provider warnings.
	if (context->captures++ % 300 == 0 || context->lastInputsValid != validInputs)
	{
		Log::Info("FG input snapshot: capture={} valid={} reset={} flags={:X} MV scale raw=({}, {}) applied=({}, {}) jitter=({}, {})",
			context->captures, validInputs, reset, settings.initFlags, scaleX, scaleY, data.motionVectorScale[0],
			data.motionVectorScale[1], data.jitterOffset[0], data.jitterOffset[1]);
		LogRegion("backbuffer", data.backBuffer, backbufferDesc);
		LogRegion("interpolated output", data.backBuffer, outputDesc);
		LogRegion("depth", data.depth, depthDesc);
		LogRegion("motion vectors", data.motionVectors, motionDesc);
		if (captureHudless)
			LogRegion("HUD-less", data.hudlessColor, hudlessDesc);
	}
	context->lastInputsValid = validInputs;

	const bool compatibleHistory = validInputs && previous.valid && !reset;
	const bool matchingRegions = compatibleHistory && SameRegion(previous.data.backBuffer, data.backBuffer) &&
		SameRegion(previous.data.depth, data.depth) && SameRegion(previous.data.motionVectors, data.motionVectors) &&
		(!captureHudless || SameRegion(previous.data.hudlessColor, data.hudlessColor));
	const bool matchingTextures = matchingRegions &&
		SameTextureDescription(previous.backbuffer.desc, frame.backbuffer.desc) &&
		SameTextureDescription(previous.depth.desc, frame.depth.desc) &&
		SameTextureDescription(previous.mvecs.desc, frame.mvecs.desc) &&
		(!captureHudless || SameTextureDescription(previous.hudless.desc, frame.hudless.desc));
	if (compatibleHistory && !matchingRegions)
		++timing.regionChanges;
	if (matchingRegions && !matchingTextures)
		++timing.inputChanges;

	context->pairValid = matchingTextures;
	frame.valid = validInputs;
}

FrameGenerator::InterpolateResult FrameGenerator::Interpolate(ID3D12GraphicsCommandList* cmdList, D3D12_RESOURCE_DESC outputDesc,
	uint32_t frameIndex, uint32_t frameCount)
{
	if (!context || !context->pairValid)
		return InterpolateResult::Skipped;

	// Later frames reuse the work recorded for frame one of this batch.
	if (frameIndex != context->nextFrameIndex || frameCount != context->batchFrameCount)
	{
		context->pairValid = false;
		return InterpolateResult::Skipped;
	}

	outputDesc.Format = TypedFormat(outputDesc.Format);
	if (outputDesc.Width != settings.width || outputDesc.Height != settings.height ||
		outputDesc.Format != settings.format || outputDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
		outputDesc.SampleDesc.Count != 1)
	{
		context->pairValid = false;
		return InterpolateResult::Skipped;
	}

	outputDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	// The game's output can live in a layout a committed UAV texture can't use
	outputDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	if (context->outputs[0] && !SameTextureDescription(context->outputDesc, outputDesc))
	{
		context->pairValid = false;
		return InterpolateResult::Skipped;
	}

	if (frameIndex == 1)
	{
		context->outputDesc = outputDesc;
		for (uint32_t i = 0; i < frameCount; i++)
		{
			if (!context->outputs[i])
				context->outputs[i] = CreateTexture(device.Get(), outputDesc, OutputState, L"dlssg-to-xefg output",
					"XeFG output");

			if (!context->outputs[i])
			{
				context->pairValid = false;
				return InterpolateResult::Failed;
			}
		}
	}

	auto fill = [](const Frame& frame, xefgd_frame_t& out)
		{
			out = frame.data;
			out.backBuffer.pResource = frame.backbuffer.texture.Get();
			out.depth.pResource = frame.depth.texture.Get();
			out.motionVectors.pResource = frame.mvecs.texture.Get();
			out.hudlessColor.pResource = frame.hudless.texture.Get();
		};

	xefgd_exec_params_t params{};
	fill(context->frames[context->current ^ 1], params.prev);
	fill(context->frames[context->current], params.next);

	// XeFG wants the same array for every frame of a pair
	static_assert(sizeof(ComPtr<ID3D12Resource>) == sizeof(ID3D12Resource*));
	params.ppOutputs = reinterpret_cast<ID3D12Resource* const*>(context->outputs);
	params.pOutputBases = context->outputBases;
	params.numInterpolatedFrames = (uint8_t)frameCount;
	params.uiCompositionEnabled = settings.uiMode != XEFGD_UI_MODE_AUTO;

	// Frame 1 runs the per pair work and generates its frame, the rest only generate theirs
	params.firstFrameIndex = frameIndex - 1;
	params.frameCount = 1;

	// Execute records the provider's dispatches into the caller's list; make sure that list's table is hooked too
	if (UseCuda(settings.model))
		xefg_cuda::Adopt(cmdList);

	auto result = XeFG::Execute(context->handle, cmdList, params);

	if (result == XEFGD_RESULT_SUCCESS)
	{
		++context->nextFrameIndex;
		return InterpolateResult::Interpolated;
	}

	context->pairValid = false;

	if (result > 0)
	{
		// Warnings, like prev and next areas differing after a dynamic resolution change
		Log::Debug("XeFG Execute warning: {}, frame {}/{}", result, frameIndex, frameCount);
		return InterpolateResult::Skipped;
	}

	Log::Error("XeFG Execute error: {}, frame {}/{}", result, frameIndex, frameCount);
	return InterpolateResult::Failed;
}

void FrameGenerator::DiscardPair()
{
	if (context)
	{
		context->pairValid = false;
		context->frames[context->current].valid = false;
	}
}

void FrameGenerator::InvalidateHistory()
{
	DiscardPair();
	timing = {};
	hudlessChangeFrames = 0;
}

void FrameGenerator::RecordTiming(Clock::time_point start, bool newBatch, InterpolateResult result)
{
	using Milliseconds = std::chrono::duration<double, std::milli>;
	const double recordMs = Milliseconds(Clock::now() - start).count();
	if (timing.windowStart == Clock::time_point{})
		timing.windowStart = start;

	const bool generated = result == InterpolateResult::Interpolated;
	++timing.calls;
	timing.generated += generated;
	timing.fallback += !generated;
	timing.recordTotalMs += recordMs;
	timing.recordMaxMs = std::max(timing.recordMaxMs, recordMs);

	if (newBatch)
	{
		if (timing.previousBatch != Clock::time_point{})
		{
			const double interval = Milliseconds(start - timing.previousBatch).count();
			recentBatchIntervals[timing.batchIntervals++ % recentBatchIntervals.size()] = interval;
			timing.batchMinMs = timing.batchMinMs == 0.0 ? interval : std::min(timing.batchMinMs, interval);
			timing.batchMaxMs = std::max(timing.batchMaxMs, interval);
		}
		timing.previousBatch = start;
		++timing.batches;
	}

	const double seconds = std::chrono::duration<double>(start - timing.windowStart).count();
	if (seconds < 5.0)
		return;

	const size_t samples = std::min<size_t>(timing.batchIntervals, recentBatchIntervals.size());
	const auto firstInterval = recentBatchIntervals.begin();
	std::sort(firstInterval, firstInterval + samples);
	const auto percentile = [this, samples](size_t percent)
		{
			return samples ? recentBatchIntervals[(samples * percent + 99) / 100 - 1] : 0.0;
		};
	Log::Info("FG timing (CPU submission): {:.1f}s, batch FPS={:.1f}, generated output FPS={:.1f}, fallback outputs={}, region changes={}, "
		"input texture changes={}, HUD-less misses={}, deferred context builds={}, "
		"batch interval min/p95/p99/max={:.2f}/{:.2f}/{:.2f}/{:.2f} ms ({} samples), Evaluate recording mean/max={:.2f}/{:.2f} ms",
		seconds, timing.batches / seconds, timing.generated / seconds, timing.fallback, timing.regionChanges,
		timing.inputChanges, timing.hudlessMisses, timing.deferredContexts,
		timing.batchMinMs, percentile(95), percentile(99), timing.batchMaxMs, samples,
		timing.recordTotalMs / timing.calls, timing.recordMaxMs);
	const auto previousBatch = timing.previousBatch;
	timing = {};
	timing.windowStart = start;
	timing.previousBatch = previousBatch;
}

NGXResult FrameGenerator::Evaluate(ID3D12GraphicsCommandList* cmdList, const NGXParameter& params)
{
	const auto start = Clock::now();
	auto backbuffer = params.GetOr<ID3D12Resource*>("DLSSG.Backbuffer", nullptr);
	auto output = params.GetOr<ID3D12Resource*>("DLSSG.OutputInterpolated", nullptr);
	auto outputReal = params.GetOr<ID3D12Resource*>("DLSSG.OutputReal", nullptr);

	if (!backbuffer || !output)
	{
		InvalidateHistory();
		Log::Error("Missing backbuffer or output");
		return NGX_FAIL_INVALID_PARAMETER;
	}

	if (outputReal)
		Copy(cmdList, outputReal, OutputState, backbuffer, BackbufferState);

	if (!params.GetOr<uint32_t>("DLSSG.EnableInterp", 1))
	{
		InvalidateHistory();

		return NGX_SUCCESS;
	}

	if (!params.GetOr<ID3D12Resource*>("DLSSG.Depth", nullptr) ||
		!params.GetOr<ID3D12Resource*>("DLSSG.MVecs", nullptr))
	{
		InvalidateHistory();
		Log::Error("Missing depth or motion vectors");
		return NGX_FAIL_INVALID_PARAMETER;
	}

	// 1 based index of the generated frame and the number of generated frames between two real frames
	const uint32_t frameCount = std::clamp(params.GetOr<uint32_t>("DLSSG.MultiFrameCount", 1), 1u, MaxFrames);
	const uint32_t frameIndex = std::clamp(params.GetOr<uint32_t>("DLSSG.MultiFrameIndex", 1), 1u, frameCount);
	const auto outputDesc = output->GetDesc();

	if (frameIndex == 1)
	{
		CaptureRealFrame(cmdList, params, backbuffer, outputDesc);
		if (context)
		{
			context->batchFrameCount = frameCount;
			context->nextFrameIndex = 1;
		}

		Plugin::Report({ settings.width, settings.height, frameCount, settings.uiMode != XEFGD_UI_MODE_AUTO,
			CurrentNetwork(settings.model), context == nullptr, settings.format == DXGI_FORMAT_R16G16B16A16_FLOAT });
	}

	const auto result = Interpolate(cmdList, outputDesc, frameIndex, frameCount);

	// A few frames after the path or context changed, say whether the tensor-core route is actually the one running
	if (result == InterpolateResult::Interpolated && UseCuda(settings.model) && !routeReported && ++routeFrames >= 8)
	{
		routeReported = true;
		const auto route = xefg_cuda::Snapshot();

		if (route.launches > routeLaunches)
			Log::Info("CUDA route: {} tensor-core kernels launched ({} layer binds, {} layers recognized)",
				route.launches - routeLaunches, route.binds, route.layers);
		else
			Log::Warn("CUDA route: no tensor-core kernel launched ({} layer binds, {} layers recognized), the DXIL port is running",
				route.binds, route.layers);
	}

	const auto* region = result == InterpolateResult::Interpolated ?
		&context->frames[context->current].data.backBuffer : nullptr;
	const bool partial = region && (region->base.x != 0 || region->base.y != 0 ||
		region->size.x != outputDesc.Width || region->size.y != outputDesc.Height);
	if (!region || partial)
	{
		// Use the real frame as a fallback and to fill pixels outside a partial output.
		const auto backbufferDesc = backbuffer->GetDesc();
		if (!SameTextureShape(backbufferDesc, outputDesc) ||
			TypedFormat(backbufferDesc.Format) != TypedFormat(outputDesc.Format))
		{
			Log::Error("Cannot copy the real frame: back buffer and interpolated output differ in size or format");
			InvalidateHistory();
			return NGX_FAIL_INVALID_PARAMETER;
		}
		Copy(cmdList, output, OutputState, backbuffer, BackbufferState);
	}

	if (region)
	{
		auto* generated = context->outputs[frameIndex - 1].Get();
		if (partial)
		{
			const D3D12_BOX box{ region->base.x, region->base.y, 0,
				region->base.x + region->size.x, region->base.y + region->size.y, 1 };
			Copy(cmdList, output, OutputState, generated, OutputState, &box);
		}
		else
			Copy(cmdList, output, OutputState, generated, OutputState);
	}

	RecordTiming(start, frameIndex == 1, result);
	return result == InterpolateResult::Failed ? NGX_FAIL : NGX_SUCCESS;
}
