#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shobjidl.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "app_icon.h"
#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl2.h"
#include "misc/cpp/imgui_stdlib.h"
#include <GLFW/glfw3.h>

#if __has_include(<hidapi/hidapi.h>)
#include <hidapi/hidapi.h>
#else
#include <hidapi.h>
#endif
#include <libusb.h>

#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
extern "C" void setMacDockIcon();
extern "C" int chooseMacMidiFile(const char* folder, char* selected, size_t selectedSize);
#endif

//The player (main.cpp) is built into this executable, the GUI starts it again with this argument
int steam_haptics_singer_main(int argc, char** argv);
static const char* const kPlayerArgument = "--player";

namespace fs = std::filesystem;

#define VALVE_VID	0x28DE

struct PlaybackOptions{
	std::string midiPath;
	int leftTrackpadGain = 0;
	int rightTrackpadGain = 0;
	int leftRumbleGain = 0;
	int rightRumbleGain = 0;
	int intervalUSec = 10000;
	int debugLevel = 0;
	bool repeat = false;
	bool directVelocity = false;
	bool noGainCurve = false;
	bool twoChannels = false;
	bool swapChannels = false;
};

enum class DeviceStatus{
	Checking,
	Found,
	NotFound,
	Error
};

struct DeviceInfo{
	DeviceStatus status = DeviceStatus::Checking;
	uint16_t productId = 0;

	bool operator==(const DeviceInfo& other) const{
		return status == other.status && productId == other.productId;
	}
};

static bool isSupportedProduct(uint16_t productId){
	switch(productId){
		case 0x1101:
		case 0x1102:
		case 0x1142:
		case 0x1205:
		case 0x1302:
		case 0x1304:
		case 0x1305:
			return true;
		default:
			return false;
	}
}

static const char* controllerName(uint16_t productId){
	switch(productId){
		case 0x1101: return "Steam Controller (2015)";
		case 0x1102: return "Steam Controller (2015, wired)";
		case 0x1142: return "Steam Controller (2015, dongle)";
		case 0x1205: return "Steam Deck";
		case 0x1302: return "Steam Controller (2026)";
		case 0x1304: return "Steam Puck";
		case 0x1305: return "Steam Machine";
		default: return "Valve device";
	}
}

static DeviceInfo scanForController(libusb_context* context){
	hid_device_info* hidDevices = hid_enumerate(VALVE_VID, 0);
	for(hid_device_info* device = hidDevices; device != NULL; device = device->next){
		if(isSupportedProduct(device->product_id)){
			const uint16_t productId = device->product_id;
			hid_free_enumeration(hidDevices);
			return {DeviceStatus::Found, productId};
		}
	}
	hid_free_enumeration(hidDevices);

	libusb_device** devices = NULL;
	const auto deviceCount = libusb_get_device_list(context, &devices);
	if(deviceCount < 0){
		return {DeviceStatus::Error, 0};
	}

	uint16_t productId = 0;
	for(ssize_t i = 0; i < deviceCount; ++i){
		libusb_device_descriptor descriptor = {};
		if(libusb_get_device_descriptor(devices[i], &descriptor) == 0
			&& descriptor.idVendor == VALVE_VID
			&& isSupportedProduct(descriptor.idProduct)){
			productId = descriptor.idProduct;
			break;
		}
	}
	libusb_free_device_list(devices, 1);
	return productId != 0
		? DeviceInfo{DeviceStatus::Found, productId}
		: DeviceInfo{DeviceStatus::NotFound, 0};
}

//Looks for a controller in the background so the interface never waits on USB
struct DeviceMonitor{
	std::atomic<bool> stopping{false};
	std::atomic<bool> paused{false};
	std::mutex infoMutex;
	DeviceInfo info;
	std::thread worker;

	void setInfo(const DeviceInfo& deviceInfo){
		std::lock_guard<std::mutex> lock(infoMutex);
		info = deviceInfo;
	}

	DeviceInfo getInfo(){
		std::lock_guard<std::mutex> lock(infoMutex);
		return info;
	}

	void start(){
		worker = std::thread([this](){
			libusb_context* context = NULL;
			if(libusb_init(&context) < 0){
				setInfo({DeviceStatus::Error, 0});
				return;
			}
			if(hid_init() != 0){
				libusb_exit(context);
				setInfo({DeviceStatus::Error, 0});
				return;
			}

			while(!stopping.load()){
				//The player owns the controller while it is playing
				if(!paused.load()){
					setInfo(scanForController(context));
				}
				for(int i = 0; i < 20 && !stopping.load(); ++i){
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				}
			}

			hid_exit();
			libusb_exit(context);
		});
	}

	void stop(){
		stopping.store(true);
		if(worker.joinable()){
			worker.join();
		}
	}

	~DeviceMonitor(){
		stop();
	}
};

static fs::path applicationPath(const char* argumentZero){
#ifdef _WIN32
	std::wstring modulePath(32768, L'\0');
	const DWORD length = GetModuleFileNameW(NULL, &modulePath[0], static_cast<DWORD>(modulePath.size()));
	if(length > 0 && length < modulePath.size()){
		modulePath.resize(length);
		return fs::path(modulePath);
	}
#elif defined(__APPLE__)
	uint32_t size = 0;
	_NSGetExecutablePath(NULL, &size);
	std::string buffer(size, '\0');
	if(_NSGetExecutablePath(&buffer[0], &size) == 0){
		std::error_code ec;
		const fs::path path = fs::canonical(fs::path(buffer.c_str()), ec);
		if(!ec){
			return path;
		}
	}
#else
	std::error_code ec;
	const fs::path path = fs::read_symlink("/proc/self/exe", ec);
	if(!ec){
		return path;
	}
#endif
	if(argumentZero == NULL){
		return fs::current_path();
	}
	std::error_code ec;
	fs::path path = fs::absolute(fs::u8path(argumentZero), ec);
	if(ec){
		return fs::current_path();
	}
	return path;
}

enum class DialogResult{
	Selected,
	Cancelled,
	Unavailable
};

#ifndef _WIN32
#ifndef __APPLE__
static std::string shellQuote(const std::string& value){
	std::string quoted = "'";
	for(char character : value){
		if(character == '\''){
			quoted += "'\\''";
		}else{
			quoted += character;
		}
	}
	return quoted + "'";
}

static DialogResult runFilePicker(const std::string& command, std::string& selected){
	FILE* pipe = popen((command + " 2>/dev/null").c_str(), "r");
	if(pipe == NULL){
		return DialogResult::Unavailable;
	}
	char buffer[4096];
	std::string output;
	while(fgets(buffer, sizeof(buffer), pipe) != NULL){
		output += buffer;
	}
	const int status = pclose(pipe);
	if(status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 127){
		return DialogResult::Unavailable;
	}
	while(!output.empty() && (output.back() == '\n' || output.back() == '\r')){
		output.pop_back();
	}
	if(output.empty()){
		return DialogResult::Cancelled;
	}
	selected = output;
	return DialogResult::Selected;
}
#endif
#endif

//Opens the file picker of the operating system
static DialogResult chooseMidiFile(GLFWwindow* window, const fs::path& folder, std::string& selected){
#ifdef _WIN32
	const HRESULT initResult = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	IFileOpenDialog* dialog = NULL;
	DialogResult result = DialogResult::Unavailable;
	if(SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))){
		const COMDLG_FILTERSPEC filters[] = {
			{L"MIDI files (*.mid, *.midi)", L"*.mid;*.midi"},
			{L"All files (*.*)", L"*.*"}
		};
		dialog->SetFileTypes(2, filters);
		dialog->SetTitle(L"Choose a MIDI file");
		if(!folder.empty()){
			IShellItem* folderItem = NULL;
			if(SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), NULL, IID_PPV_ARGS(&folderItem)))){
				dialog->SetFolder(folderItem);
				folderItem->Release();
			}
		}
		result = DialogResult::Cancelled;
		if(SUCCEEDED(dialog->Show(glfwGetWin32Window(window)))){
			IShellItem* item = NULL;
			if(SUCCEEDED(dialog->GetResult(&item))){
				PWSTR path = NULL;
				if(SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))){
					selected = fs::path(path).u8string();
					CoTaskMemFree(path);
					result = DialogResult::Selected;
				}
				item->Release();
			}
		}
		dialog->Release();
	}
	if(SUCCEEDED(initResult)){
		CoUninitialize();
	}
	return result;
#elif defined(__APPLE__)
	(void)window;
	char path[4096] = {0};
	const int result = chooseMacMidiFile(folder.string().c_str(), path, sizeof(path));
	if(result > 0){
		selected = path;
		return DialogResult::Selected;
	}
	return result == 0 ? DialogResult::Cancelled : DialogResult::Unavailable;
#else
	(void)window;
	const std::string start = folder.empty() ? std::string() : folder.string() + "/";
	DialogResult result = runFilePicker("zenity --file-selection --title='Choose a MIDI file' "
		"--file-filter='MIDI files | *.mid *.midi *.MID *.MIDI' --file-filter='All files | *' --filename="
		+ shellQuote(start), selected);
	if(result == DialogResult::Unavailable){
		result = runFilePicker("kdialog --title 'Choose a MIDI file' --getopenfilename "
			+ shellQuote(start) + " '*.mid *.midi|MIDI files'", selected);
	}
	return result;
#endif
}

struct PlaybackProcess{
#ifdef _WIN32
	HANDLE handle = NULL;
	DWORD processId = 0;
#else
	pid_t processId = -1;
#endif
	bool running = false;
	bool stopping = false;
	bool finished = false;
	int exitCode = 0;
	std::chrono::steady_clock::time_point stopRequestedAt;
	std::string error;

	bool start(const fs::path& executable, const fs::path& workingDirectory, const std::vector<std::string>& arguments){
		if(running){
			return false;
		}
		error.clear();
		stopping = false;
		finished = false;
		exitCode = 0;

#ifdef _WIN32
		auto toWide = [](const std::string& value){
			if(value.empty()){
				return std::wstring();
			}
			const int length = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, NULL, 0);
			if(length <= 0){
				return std::wstring();
			}
			std::wstring result(static_cast<size_t>(length), L'\0');
			MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, &result[0], length);
			result.pop_back();
			return result;
		};
		auto quote = [](const std::wstring& value){
			std::wstring result = L"\"";
			size_t backslashes = 0;
			for(wchar_t character : value){
				if(character == L'\\'){
					++backslashes;
				}else if(character == L'"'){
					result.append(backslashes * 2 + 1, L'\\');
					result += L'"';
					backslashes = 0;
				}else{
					result.append(backslashes, L'\\');
					result += character;
					backslashes = 0;
				}
			}
			result.append(backslashes * 2, L'\\');
			result += L'"';
			return result;
		};

		std::wstring commandLine = quote(executable.wstring());
		for(const std::string& argument : arguments){
			const std::wstring wideArgument = toWide(argument);
			if(wideArgument.empty() && !argument.empty()){
				error = "Could not convert a process argument to UTF-16.";
				return false;
			}
			commandLine += L' ';
			commandLine += quote(wideArgument);
		}

		SECURITY_ATTRIBUTES securityAttributes = {};
		securityAttributes.nLength = sizeof(securityAttributes);
		securityAttributes.bInheritHandle = TRUE;
		HANDLE nullHandle = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
			FILE_SHARE_READ | FILE_SHARE_WRITE, &securityAttributes, OPEN_EXISTING, 0, NULL);
		if(nullHandle == INVALID_HANDLE_VALUE){
			error = "Could not open the player's output stream.";
			return false;
		}

		STARTUPINFOW startupInfo = {};
		startupInfo.cb = sizeof(startupInfo);
		startupInfo.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
		startupInfo.wShowWindow = SW_HIDE;
		startupInfo.hStdInput = nullHandle;
		startupInfo.hStdOutput = nullHandle;
		startupInfo.hStdError = nullHandle;
		PROCESS_INFORMATION processInfo = {};
		const BOOL created = CreateProcessW(executable.wstring().c_str(), &commandLine[0],
			NULL, NULL, TRUE, CREATE_NEW_CONSOLE | CREATE_NEW_PROCESS_GROUP,
			NULL, workingDirectory.wstring().c_str(), &startupInfo, &processInfo);
		CloseHandle(nullHandle);
		if(!created){
			error = "Could not start the player (Windows error "
				+ std::to_string(GetLastError()) + ").";
			return false;
		}

		CloseHandle(processInfo.hThread);
		handle = processInfo.hProcess;
		processId = processInfo.dwProcessId;
#else
		std::vector<std::string> commandArguments;
		commandArguments.reserve(arguments.size() + 1);
		commandArguments.push_back(executable.string());
		commandArguments.insert(commandArguments.end(), arguments.begin(), arguments.end());
		std::vector<char*> argumentPointers;
		argumentPointers.reserve(commandArguments.size() + 1);
		for(std::string& argument : commandArguments){
			argumentPointers.push_back(&argument[0]);
		}
		argumentPointers.push_back(NULL);
		const pid_t child = fork();
		if(child < 0){
			error = "Could not create the playback process.";
			return false;
		}
		if(child == 0){
			//The player waits for Enter on exit, give it an empty input and drop its output
			const int nullDescriptor = open("/dev/null", O_RDWR);
			if(nullDescriptor >= 0){
				dup2(nullDescriptor, STDIN_FILENO);
				dup2(nullDescriptor, STDOUT_FILENO);
				dup2(nullDescriptor, STDERR_FILENO);
			}
			if(chdir(workingDirectory.c_str()) != 0){
				_exit(126);
			}
			execv(executable.c_str(), argumentPointers.data());
			_exit(127);
		}
		processId = child;
#endif
		running = true;
		return true;
	}

	void requestStop(){
		if(!running || stopping){
			return;
		}
		stopping = true;
		stopRequestedAt = std::chrono::steady_clock::now();
#ifdef _WIN32
		if(AttachConsole(processId)){
			SetConsoleCtrlHandler(NULL, TRUE);
			GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, processId);
			FreeConsole();
			SetConsoleCtrlHandler(NULL, FALSE);
		}
#else
		kill(processId, SIGINT);
#endif
	}

	void poll(){
		if(!running){
			return;
		}
#ifdef _WIN32
		DWORD code = STILL_ACTIVE;
		if(!GetExitCodeProcess(handle, &code)){
			error = "Could not read the player's status (Windows error "
				+ std::to_string(GetLastError()) + ").";
			code = 1;
		}
		if(code != STILL_ACTIVE){
			exitCode = static_cast<int>(code);
			CloseHandle(handle);
			handle = NULL;
			running = false;
			finished = true;
			return;
		}
		if(stopping && std::chrono::steady_clock::now() - stopRequestedAt > std::chrono::seconds(3)){
			TerminateProcess(handle, 1);
		}
#else
		int status = 0;
		const pid_t result = waitpid(processId, &status, WNOHANG);
		if(result == processId){
			exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
			running = false;
			finished = true;
			return;
		}
		if(result < 0 && errno != EINTR){
			error = "Could not read the player's status.";
			exitCode = 1;
			running = false;
			return;
		}
		if(stopping && std::chrono::steady_clock::now() - stopRequestedAt > std::chrono::seconds(3)){
			kill(processId, SIGKILL);
		}
#endif
	}

	void stopAndWait(){
		requestStop();
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
		while(running && std::chrono::steady_clock::now() < deadline){
			poll();
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
#ifdef _WIN32
		if(running){
			TerminateProcess(handle, 1);
			WaitForSingleObject(handle, 1000);
			CloseHandle(handle);
			handle = NULL;
			running = false;
		}
#else
		if(running){
			kill(processId, SIGKILL);
			while(waitpid(processId, NULL, 0) < 0 && errno == EINTR){}
			running = false;
		}
#endif
	}
};

static const ImVec4 kAccentColor(0.43f, 0.71f, 0.88f, 1.0f);

static void setSteamStyle(float scale){
	ImGui::StyleColorsDark();
	ImGuiStyle& style = ImGui::GetStyle();
	style.WindowRounding = 0.0f;
	style.ChildRounding = 0.0f;
	style.PopupRounding = 0.0f;
	style.FrameRounding = 2.0f;
	style.GrabRounding = 2.0f;
	style.ScrollbarRounding = 2.0f;
	style.WindowBorderSize = 0.0f;
	style.FrameBorderSize = 1.0f;
	style.WindowPadding = ImVec2(16.0f, 14.0f);
	style.FramePadding = ImVec2(10.0f, 7.0f);
	style.ItemSpacing = ImVec2(12.0f, 10.0f);
	style.ScaleAllSizes(scale);
	style.FontScaleDpi = scale;

	ImVec4* colors = style.Colors;
	colors[ImGuiCol_WindowBg] = ImVec4(0.055f, 0.071f, 0.090f, 1.00f);
	colors[ImGuiCol_ChildBg] = ImVec4(0.090f, 0.125f, 0.165f, 1.00f);
	colors[ImGuiCol_PopupBg] = ImVec4(0.075f, 0.105f, 0.145f, 0.98f);
	colors[ImGuiCol_Border] = ImVec4(0.17f, 0.23f, 0.29f, 1.00f);
	colors[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.15f, 0.20f, 1.00f);
	colors[ImGuiCol_FrameBgHovered] = ImVec4(0.16f, 0.23f, 0.30f, 1.00f);
	colors[ImGuiCol_FrameBgActive] = ImVec4(0.17f, 0.28f, 0.37f, 1.00f);
	colors[ImGuiCol_Button] = ImVec4(0.12f, 0.36f, 0.52f, 1.00f);
	colors[ImGuiCol_ButtonHovered] = ImVec4(0.18f, 0.48f, 0.66f, 1.00f);
	colors[ImGuiCol_ButtonActive] = ImVec4(0.10f, 0.31f, 0.45f, 1.00f);
	colors[ImGuiCol_Header] = ImVec4(0.13f, 0.36f, 0.51f, 0.70f);
	colors[ImGuiCol_HeaderHovered] = ImVec4(0.17f, 0.45f, 0.62f, 0.90f);
	colors[ImGuiCol_CheckMark] = ImVec4(0.37f, 0.72f, 0.91f, 1.00f);
	colors[ImGuiCol_SliderGrab] = ImVec4(0.24f, 0.56f, 0.75f, 1.00f);
	colors[ImGuiCol_SliderGrabActive] = ImVec4(0.37f, 0.72f, 0.91f, 1.00f);
	colors[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.56f, 0.62f, 1.00f);
}

static void loadInterfaceFont(){
	ImGuiIO& io = ImGui::GetIO();
#ifdef _WIN32
	const char* fontPaths[] = {
		"C:\\Windows\\Fonts\\segoeui.ttf",
		"C:\\Windows\\Fonts\\arial.ttf"
	};
#elif defined(__APPLE__)
	const char* fontPaths[] = {
		"/System/Library/Fonts/Supplemental/Arial.ttf",
		"/Library/Fonts/Arial.ttf"
	};
#else
	const char* fontPaths[] = {
		"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
		"/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
		"/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"
	};
#endif
	for(const char* fontPath : fontPaths){
		std::error_code ec;
		if(fs::is_regular_file(fontPath, ec) && io.Fonts->AddFontFromFileTTF(fontPath, 16.0f) != NULL){
			return;
		}
	}
}

struct DropContext{
	PlaybackOptions* options;
	std::string* status;
};

static bool hasMidiExtension(const fs::path& path){
	std::string extension = path.extension().string();
	std::transform(extension.begin(), extension.end(), extension.begin(),
		[](unsigned char value){ return static_cast<char>(std::tolower(value)); });
	return extension == ".mid" || extension == ".midi";
}

static void handleFileDrop(GLFWwindow* window, int pathCount, const char** paths){
	DropContext* context = static_cast<DropContext*>(glfwGetWindowUserPointer(window));
	if(context == NULL){
		return;
	}
	for(int i = 0; i < pathCount; ++i){
		const fs::path path = fs::u8path(paths[i]);
		if(hasMidiExtension(path)){
			context->options->midiPath = path.u8string();
			*context->status = "Selected " + path.filename().u8string();
			return;
		}
	}
	*context->status = "Drop a .mid or .midi file.";
}

static std::vector<std::string> buildArguments(const PlaybackOptions& options){
	std::vector<std::string> arguments = {
		kPlayerArgument,
		"-l" + std::to_string(options.leftTrackpadGain),
		"-r" + std::to_string(options.rightTrackpadGain),
		"-n" + std::to_string(options.leftRumbleGain),
		"-m" + std::to_string(options.rightRumbleGain),
		"-i" + std::to_string(options.intervalUSec),
		"-d" + std::to_string(options.debugLevel)
	};
	if(options.repeat) arguments.push_back("-p");
	if(options.directVelocity) arguments.push_back("-v");
	if(options.noGainCurve) arguments.push_back("-u");
	if(options.twoChannels) arguments.push_back("-t");
	if(options.swapChannels) arguments.push_back("-s");
	arguments.push_back(options.midiPath);
	return arguments;
}

static std::string describeDevice(const DeviceInfo& info){
	switch(info.status){
		case DeviceStatus::Found:
		{
			char productId[5] = {};
			std::snprintf(productId, sizeof(productId), "%04X", info.productId);
			return std::string(controllerName(info.productId)) + "  |  USB " + "28DE:" + productId;
		}
		case DeviceStatus::NotFound:
			return "No compatible Steam device detected";
		case DeviceStatus::Error:
			return "Could not scan for Steam devices";
		case DeviceStatus::Checking:
			break;
	}
	return "Scanning for Steam devices...";
}

static ImVec4 deviceColor(DeviceStatus status){
	switch(status){
		case DeviceStatus::Found: return ImVec4(0.39f, 0.78f, 0.49f, 1.0f);
		case DeviceStatus::NotFound: return ImVec4(0.72f, 0.75f, 0.79f, 1.0f);
		case DeviceStatus::Error: return ImVec4(0.88f, 0.52f, 0.42f, 1.0f);
		case DeviceStatus::Checking: break;
	}
	return ImVec4(0.76f, 0.68f, 0.36f, 1.0f);
}

//A label on the left, a slider in the middle and its value on the right
static void gainRow(const char* label, const char* id, int* value, float labelWidth, float valueWidth){
	const float startX = ImGui::GetCursorPosX();
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(label);
	ImGui::SameLine(startX + labelWidth);
	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - valueWidth - ImGui::GetStyle().ItemSpacing.x);
	ImGui::SliderInt(id, value, -64, 63, "");
	ImGui::SameLine();
	ImGui::AlignTextToFramePadding();
	ImGui::Text("%+d", *value);
}

static int runPlayer(int argc, char** argv){
#ifdef _WIN32
	//The interface stops the player with Ctrl+Break, which needs a console (it stays hidden)
	if(GetConsoleWindow() == NULL){
		AllocConsole();
	}
#endif
	argv[1] = argv[0];
	return steam_haptics_singer_main(argc - 1, argv + 1);
}

static int runApplication(const char* argumentZero){
	if(!glfwInit()){
		return 1;
	}

	glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);
	GLFWwindow* window = glfwCreateWindow(1000, 640, "Steam Haptics Singer", NULL, NULL);
	if(window == NULL){
		glfwTerminate();
		return 1;
	}
	const GLFWimage icons[] = {
		{kAppIcon32Size, kAppIcon32Size, const_cast<unsigned char*>(kAppIcon32Pixels)},
		{kAppIcon64Size, kAppIcon64Size, const_cast<unsigned char*>(kAppIcon64Pixels)}
	};
	glfwSetWindowIcon(window, 2, icons);
#ifdef __APPLE__
	setMacDockIcon();
#endif
	float scale = 1.0f;
	float scaleY = 1.0f;
	glfwGetWindowContentScale(window, &scale, &scaleY);
	scale = std::max(scale, 1.0f);
	glfwSetWindowSizeLimits(window, static_cast<int>(760 * scale), static_cast<int>(600 * scale), GLFW_DONT_CARE, GLFW_DONT_CARE);
	glfwMakeContextCurrent(window);
	glfwSwapInterval(1);

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGui::GetIO().IniFilename = NULL;
	loadInterfaceFont();
	setSteamStyle(scale);
	ImGui_ImplGlfw_InitForOpenGL(window, true);
	ImGui_ImplOpenGL2_Init();

	const fs::path executablePath = applicationPath(argumentZero);
	const fs::path applicationDirectory = executablePath.parent_path();

	PlaybackOptions options;
	PlaybackProcess process;
	DeviceMonitor deviceMonitor;
	deviceMonitor.start();
	std::string status = "Select a MIDI file to get started.";
	DropContext dropContext = {&options, &status};
	glfwSetWindowUserPointer(window, &dropContext);
	glfwSetDropCallback(window, handleFileDrop);
	bool browseRequested = false;
	DeviceInfo shownDevice = {DeviceStatus::Error, 0xFFFF};
	std::string deviceSummary;

	while(!glfwWindowShouldClose(window)){
		process.poll();
		deviceMonitor.paused.store(process.running);
		if(!process.error.empty()){
			status = process.error;
			process.error.clear();
		}else if(process.finished){
			status = process.stopping
				? "Playback stopped."
				: process.exitCode == 0
					? "Playback finished."
					: "Playback ended with code " + std::to_string(process.exitCode) + ". Is the controller connected?";
			process.stopping = false;
			process.finished = false;
		}else if(process.running){
			status = process.stopping ? "Stopping playback..." : "Now playing.";
		}

		const DeviceInfo deviceInfo = deviceMonitor.getInfo();
		if(!(deviceInfo == shownDevice)){
			shownDevice = deviceInfo;
			deviceSummary = describeDevice(deviceInfo);
		}
		const ImVec4 statusColor = deviceColor(deviceInfo.status);

		ImGui_ImplOpenGL2_NewFrame();
		ImGui_ImplGlfw_NewFrame();
		ImGui::NewFrame();
		const ImGuiStyle& style = ImGui::GetStyle();

		ImGui::SetNextWindowPos(ImVec2(0, 0));
		ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
		ImGui::Begin("Steam Haptics Singer", NULL,
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollWithMouse |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);

		//Header: application name on the left, detected device on the right
		const float dotRadius = 4.0f * scale;
		const float dotWidth = dotRadius * 2.0f + style.ItemSpacing.x * 0.5f;
		const float summaryWidth = ImGui::CalcTextSize(deviceSummary.c_str()).x + dotWidth;
		ImGui::TextColored(kAccentColor, "STEAM HAPTICS SINGER");
		ImGui::SameLine(ImGui::GetWindowWidth() - style.WindowPadding.x - summaryWidth);
		const ImVec2 dotOrigin = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddCircleFilled(
			ImVec2(dotOrigin.x + dotRadius, dotOrigin.y + ImGui::GetTextLineHeight() * 0.5f),
			dotRadius, ImGui::ColorConvertFloat4ToU32(statusColor));
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dotWidth);
		ImGui::TextColored(statusColor, "%s", deviceSummary.c_str());
		ImGui::Separator();

		//MIDI file
		ImGui::TextColored(kAccentColor, "MIDI FILE");
		ImGui::SameLine();
		ImGui::TextDisabled("Browse for a file or drop it in this window.");
		const float browseWidth = 120.0f * scale;
		ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - browseWidth - style.ItemSpacing.x);
		ImGui::InputTextWithHint("##midiPath", "Drop a .mid or .midi file here...", &options.midiPath);
		ImGui::SameLine();
		if(ImGui::Button("Browse...", ImVec2(browseWidth, 0.0f))){
			browseRequested = true;
		}

		//Playback and gain cards share the same row count, so they end at the same height
		const ImGuiChildFlags cardFlags = ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY;
		const ImGuiWindowFlags cardWindowFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
		const float cardWidth = (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * 0.5f;
		ImGui::BeginChild("Playback", ImVec2(cardWidth, 0.0f), cardFlags, cardWindowFlags);
		ImGui::TextColored(kAccentColor, "PLAYBACK");
		ImGui::Separator();
		ImGui::Checkbox("Repeat song", &options.repeat);
		ImGui::Checkbox("MIDI velocity controls gain", &options.directVelocity);
		ImGui::Checkbox("Disable gain curves", &options.noGainCurve);
		ImGui::Checkbox("Limit to two channels (Controller 2026)", &options.twoChannels);
		ImGui::Checkbox("Swap rumble and trackpads (Controller 2026)", &options.swapChannels);
		ImGui::EndChild();

		ImGui::SameLine();
		ImGui::BeginChild("Gain", ImVec2(0.0f, 0.0f), cardFlags, cardWindowFlags);
		ImGui::TextColored(kAccentColor, "GAIN MODIFIERS");
		ImGui::Separator();
		const float labelWidth = 120.0f * scale;
		const float valueWidth = 36.0f * scale;
		gainRow("Left trackpad", "##leftTrackpad", &options.leftTrackpadGain, labelWidth, valueWidth);
		gainRow("Right trackpad", "##rightTrackpad", &options.rightTrackpadGain, labelWidth, valueWidth);
		gainRow("Left rumble", "##leftRumble", &options.leftRumbleGain, labelWidth, valueWidth);
		gainRow("Right rumble", "##rightRumble", &options.rightRumbleGain, labelWidth, valueWidth);
		ImGui::AlignTextToFramePadding();
		ImGui::TextDisabled("Values from -64 to +63");
		ImGui::EndChild();

		ImGui::BeginChild("Advanced", ImVec2(0.0f, 0.0f), cardFlags, cardWindowFlags);
		ImGui::TextColored(kAccentColor, "ADVANCED");
		ImGui::Separator();
		const float advancedWidth = ImGui::GetContentRegionAvail().x;
		const float debugWidth = std::min(advancedWidth * 0.34f, 260.0f * scale);
		const float intervalWidth = advancedWidth - debugWidth - style.ItemSpacing.x;
		const float advancedStartX = ImGui::GetCursorPosX();
		ImGui::TextDisabled("Player interval (microseconds)");
		ImGui::SameLine(advancedStartX + intervalWidth + style.ItemSpacing.x);
		ImGui::TextDisabled("USB debug level");
		ImGui::SetNextItemWidth(intervalWidth);
		ImGui::SliderInt("##interval", &options.intervalUSec, 1, 1000000, "%d", ImGuiSliderFlags_Logarithmic);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(debugWidth);
		const char* debugLevels[] = {"0 - None", "1 - Errors", "2 - Warnings", "3 - Information", "4 - Debug"};
		ImGui::Combo("##debugLevel", &options.debugLevel, debugLevels, IM_ARRAYSIZE(debugLevels));
		ImGui::EndChild();

		//Start / stop, centered
		const float buttonWidth = 240.0f * scale;
		ImGui::SetCursorPosX((ImGui::GetWindowWidth() - buttonWidth) * 0.5f);
		const char* hint = status.c_str();
		if(process.running){
			if(ImGui::Button("STOP PLAYBACK", ImVec2(buttonWidth, 44.0f * scale))){
				process.requestStop();
			}
		}else{
			const bool hasTrack = !options.midiPath.empty();
			const bool deviceReady = deviceInfo.status == DeviceStatus::Found;
			ImGui::BeginDisabled(!hasTrack || !deviceReady);
			if(ImGui::Button("START PLAYBACK", ImVec2(buttonWidth, 44.0f * scale))){
				std::error_code ec;
				const fs::path midiPath = fs::absolute(fs::u8path(options.midiPath), ec);
				if(ec || !fs::is_regular_file(midiPath, ec)){
					status = "This MIDI file does not exist.";
				}else{
					std::vector<std::string> arguments = buildArguments(options);
					arguments.back() = midiPath.u8string();
					status = process.start(executablePath, applicationDirectory, arguments)
						? "Starting playback..." : process.error;
				}
			}
			ImGui::EndDisabled();
			if(!deviceReady && deviceInfo.status != DeviceStatus::Checking){
				hint = "Connect a Steam Controller or Steam Deck to start playback.";
			}
		}
		const float hintWidth = ImGui::CalcTextSize(hint).x;
		ImGui::SetCursorPosX((ImGui::GetWindowWidth() - hintWidth) * 0.5f);
		ImGui::TextDisabled("%s", hint);
		ImGui::End();

		ImGui::Render();
		int displayWidth = 0;
		int displayHeight = 0;
		glfwGetFramebufferSize(window, &displayWidth, &displayHeight);
		glViewport(0, 0, displayWidth, displayHeight);
		glClearColor(0.055f, 0.071f, 0.090f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		ImGui_ImplOpenGL2_RenderDrawData(ImGui::GetDrawData());
		glfwSwapBuffers(window);

		if(browseRequested){
			browseRequested = false;
			fs::path startFolder;
			if(!options.midiPath.empty()){
				std::error_code ec;
				const fs::path parent = fs::absolute(fs::u8path(options.midiPath), ec).parent_path();
				if(!ec && fs::is_directory(parent, ec)){
					startFolder = parent;
				}
			}
			std::string selected;
			switch(chooseMidiFile(window, startFolder, selected)){
				case DialogResult::Selected:
					options.midiPath = selected;
					status = "Selected " + fs::u8path(selected).filename().u8string();
					break;
				case DialogResult::Unavailable:
					status = "No file dialog found. Install zenity or kdialog, or drop a MIDI file in the window.";
					break;
				case DialogResult::Cancelled:
					break;
			}
		}

		//Only redraw continuously while something is being edited, otherwise sleep until an event
		if(ImGui::IsAnyItemActive() || ImGui::GetIO().WantTextInput){
			glfwPollEvents();
		}else{
			glfwWaitEventsTimeout(0.5);
		}
	}

	deviceMonitor.stop();
	process.stopAndWait();
	ImGui_ImplOpenGL2_Shutdown();
	ImGui_ImplGlfw_Shutdown();
	ImGui::DestroyContext();
	glfwDestroyWindow(window);
	glfwTerminate();
	return 0;
}

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int){
	if(__argc > 1 && std::strcmp(__argv[1], kPlayerArgument) == 0){
		return runPlayer(__argc, __argv);
	}
	return runApplication(NULL);
}
#else
int main(int argc, char** argv){
	if(argc > 1 && std::strcmp(argv[1], kPlayerArgument) == 0){
		return runPlayer(argc, argv);
	}
	return runApplication(argc > 0 ? argv[0] : NULL);
}
#endif
