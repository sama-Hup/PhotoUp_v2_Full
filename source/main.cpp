#include <switch.h>
#include <usbhsfs.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>

#include <cstdio>
#include <csetjmp>
#include <jpeglib.h>
#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "font8x8.h"

static constexpr int SCREEN_W   = 1280;
static constexpr int SCREEN_H   = 720;
static constexpr int HEADER_H   = 48;
static constexpr int TOOLBAR_H  = 42;
static constexpr int FOOTER_H   = 52;
static constexpr int SIDEBAR_W  = 236;
static constexpr int THUMB_W    = 196;
static constexpr int THUMB_H    = 112;
static constexpr int THUMB_GAP  = 12;
static constexpr int THUMB_SLOT = THUMB_H + THUMB_GAP;
static constexpr int SIDEBAR_PAD_TOP = 10;

static constexpr int MAX_THUMB_CACHE   = 256;
static constexpr int MAX_PREVIEW_CACHE = 20;
static constexpr int NUM_WORKERS       = 2;

static constexpr int BROWSER_ROW_H = 44;
static constexpr int BROWSER_VISIBLE_ROWS = (SCREEN_H - HEADER_H - FOOTER_H - 16) / BROWSER_ROW_H;

struct FileEntry {
    std::string name;
    std::string fullPath;
    bool isDir = false;
    off_t size = 0;
};

struct TrashRecord {
    std::string origPath;
    std::string trashPath;
    std::string name;
    std::string dirPath;
};

static const char* TRASH_DIR = "sdmc:/switch/PhotoUp/.trash";

static void ensureTrashDir() {
    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/PhotoUp", 0777);
    mkdir(TRASH_DIR, 0777);
}

static bool isDriveRootPath(const std::string& p) {
    if (p.size() < 3) return false;
    auto colon = p.find(":/");
    return (colon != std::string::npos && colon + 2 == p.size());
}

static std::string getDrivePrefix(const std::string& p) {
    auto colon = p.find(":/");
    if (colon == std::string::npos) return "sdmc:/";
    return p.substr(0, colon + 2);
}

static std::string getTrashDirForPath(const std::string& filePath) {
    std::string drv = getDrivePrefix(filePath);
    if (drv == "sdmc:/") {
        ensureTrashDir();
        return TRASH_DIR;
    }
    std::string usbTrash = drv + ".photoup_trash";
    mkdir(usbTrash.c_str(), 0777);
    return usbTrash;
}

struct StorageDrive {
    std::string rootPath; // e.g. "ums0:/"
    std::string label;    // e.g. "USB OTG (ums0:/)"
};

static std::string trimStr(const std::string& s);
static Result g_usbInitRc = 0;

static bool initUsbOtgRobust() {
    for (u8 idx = 0; idx < 3; ++idx) {
        Result rc = usbHsFsInitialize(idx);
        g_usbInitRc = rc;
        if (R_SUCCEEDED(rc)) {
            usbHsFsSetFileSystemMountFlags(UsbHsFsMountFlags_ReplayJournal | UsbHsFsMountFlags_IgnoreCaseSensitivity);
            return true;
        }
    }
    return false;
}

static std::vector<StorageDrive> listMountedUsbDrives(bool usbReady) {
    std::vector<StorageDrive> out;
    if (!usbReady) return out;
    u32 count = usbHsFsGetMountedDeviceCount();
    if (count == 0) return out;
    if (count > 32) count = 32;
    std::vector<UsbHsFsDevice> devs(count);
    u32 listed = usbHsFsListMountedDevices(devs.data(), count);
    for (u32 i = 0; i < listed; ++i) {
        std::string nm = devs[i].name;
        if (nm.empty()) continue;
        if (nm.back() == ':') nm += '/';
        else if (nm.find(":/") == std::string::npos) nm += ":/";
        std::string prod = trimStr(devs[i].product_name);
        std::string lbl = prod.empty()
            ? ("USB OTG " + std::to_string(i + 1) + " (" + nm + ")")
            : ("USB: " + prod + " (" + nm + ")");
        out.push_back({nm, lbl});
    }
    return out;
}

static const char* SETTINGS_FILE = "sdmc:/switch/PhotoUp/settings.ini";

struct AppSettings {
    std::string gdriveUrl;
    std::string geminiApiKey;
};

static std::string trimStr(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

static AppSettings loadSettings() {
    AppSettings st;
    FILE* fp = std::fopen(SETTINGS_FILE, "rb");
    if (!fp) return st;
    char line[1024];
    while (std::fgets(line, sizeof(line), fp)) {
        std::string s = trimStr(line);
        if (s.rfind("gdrive_url=", 0) == 0) {
            st.gdriveUrl = trimStr(s.substr(11));
        } else if (s.rfind("gemini_api_key=", 0) == 0) {
            st.geminiApiKey = trimStr(s.substr(15));
        }
    }
    std::fclose(fp);
    return st;
}

static bool saveSettings(const AppSettings& st) {
    ensureTrashDir();
    FILE* fp = std::fopen(SETTINGS_FILE, "wb");
    if (!fp) return false;
    std::fprintf(fp, "gdrive_url=%s\n", st.gdriveUrl.c_str());
    std::fprintf(fp, "gemini_api_key=%s\n", st.geminiApiKey.c_str());
    std::fclose(fp);
    return true;
}

static bool editTextWithKeyboard(std::string& val, const char* header, const char* guide) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, header);
    swkbdConfigSetGuideText(&kbd, guide);
    swkbdConfigSetInitialText(&kbd, val.c_str());
    swkbdConfigSetStringLenMax(&kbd, 511);

    char outBuf[512] = {0};
    Result rc = swkbdShow(&kbd, outBuf, sizeof(outBuf));
    swkbdClose(&kbd);
    if (R_SUCCEEDED(rc)) {
        val = trimStr(outBuf);
        return true;
    }
    return false;
}

static std::string maskApiKey(const std::string& key) {
    if (key.empty()) return "(Not configured - press X to enter API Key)";
    if (key.size() <= 10) return "**********";
    return key.substr(0, 6) + "****************" + key.substr(key.size() - 4);
}

static std::string urlEncode(const std::string& s) {
    static const char* HEX = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(HEX[(c >> 4) & 0xF]);
            out.push_back(HEX[c & 0xF]);
        }
    }
    return out;
}

static std::string base64Encode(const uint8_t* data, size_t len) {
    static const char* TBL = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < len) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(TBL[(v >> 18) & 63]);
        out.push_back(TBL[(v >> 12) & 63]);
        out.push_back(TBL[(v >> 6) & 63]);
        out.push_back(TBL[v & 63]);
        i += 3;
    }
    if (i < len) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        out.push_back(TBL[(v >> 18) & 63]);
        out.push_back(TBL[(v >> 12) & 63]);
        out.push_back((i + 1 < len) ? TBL[(v >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

static size_t curlCaptureWrite(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    if (out->size() < 4096) {
        out->append(static_cast<const char*>(ptr), std::min(size * nmemb, static_cast<size_t>(4096) - out->size()));
    }
    return size * nmemb;
}

static bool uploadSingleFileToDrive(const std::string& baseUrl, const std::string& filePath,
                                    const std::string& fileName, std::string& errOut) {
    errOut.clear();
    if (baseUrl.find("drive.google.com") != std::string::npos) {
        errOut = "Use Apps Script URL (script.google.com/.../exec), not Drive folder URL";
        return false;
    }

    FILE* fp = std::fopen(filePath.c_str(), "rb");
    if (!fp) { errOut = "Cannot open file"; return false; }
    std::fseek(fp, 0, SEEK_END);
    long fsize = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (fsize <= 0 || fsize > 40 * 1024 * 1024) {
        std::fclose(fp);
        errOut = "File empty or >40MB";
        return false;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(fsize));
    size_t nread = std::fread(raw.data(), 1, raw.size(), fp);
    std::fclose(fp);
    if (nread != raw.size()) { errOut = "File read error"; return false; }

    std::string b64 = base64Encode(raw.data(), raw.size());
    raw.clear();
    raw.shrink_to_fit();

    std::string fullUrl = baseUrl;
    fullUrl += (fullUrl.find('?') == std::string::npos) ? "?filename=" : "&filename=";
    fullUrl += urlEncode(fileName);

    CURL* curl = curl_easy_init();
    if (!curl) { errOut = "CURL init failed"; return false; }

    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: text/plain");
    hdrs = curl_slist_append(hdrs, "Expect:");
    hdrs = curl_slist_append(hdrs, "User-Agent: PhotoUp/2.1");

    std::string respBody;
    curl_easy_setopt(curl, CURLOPT_URL, fullUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, b64.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(b64.size()));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlCaptureWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &respBody);

    CURLcode res = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        char ebuf[96];
        std::snprintf(ebuf, sizeof(ebuf), "Net err %d (check Wi-Fi/DNS)", static_cast<int>(res));
        errOut = ebuf;
        return false;
    }
    if (httpCode < 200 || httpCode >= 400) {
        char ebuf[96];
        std::snprintf(ebuf, sizeof(ebuf), "HTTP %ld (check Apps Script Deploy=Anyone)", httpCode);
        errOut = ebuf;
        return false;
    }
    if (respBody.find("\"ok\":false") != std::string::npos) {
        errOut = "Apps Script error (check FOLDER_ID)";
        return false;
    }
    return true;
}

struct UploadStatus {
    bool active = false;
    bool finished = false;
    int doneCount = 0;
    int okCount = 0;
    int failCount = 0;
    int totalCount = 0;
    std::string currentName;
    std::string lastError;
};

class AsyncUploader {
public:
    ~AsyncUploader() { cancelAndJoin(); }

    void startBatch(const std::string& url, const std::vector<FileEntry>& files) {
        cancelAndJoin();
        if (files.empty() || url.empty()) return;
        cancel_ = false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            status_ = UploadStatus{};
            status_.active = true;
            status_.totalCount = static_cast<int>(files.size());
        }
        std::vector<FileEntry> copy = files;
        worker_ = std::thread([this, url, copy]() {
            int ok = 0, fail = 0;
            for (size_t i = 0; i < copy.size(); ++i) {
                if (cancel_.load()) break;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    status_.currentName = copy[i].name;
                }
                std::string fileErr;
                bool s = uploadSingleFileToDrive(url, copy[i].fullPath, copy[i].name, fileErr);
                if (s) ++ok; else ++fail;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    status_.doneCount = static_cast<int>(i + 1);
                    status_.okCount = ok;
                    status_.failCount = fail;
                    if (!s && !fileErr.empty()) status_.lastError = fileErr;
                }
            }
            {
                std::lock_guard<std::mutex> lk(mtx_);
                status_.active = false;
                status_.finished = true;
            }
        });
    }

    void cancelAndJoin() {
        cancel_ = true;
        if (worker_.joinable()) worker_.join();
    }

    UploadStatus snapshot(bool& justFinished) {
        std::lock_guard<std::mutex> lk(mtx_);
        justFinished = status_.finished;
        if (status_.finished) status_.finished = false;
        return status_;
    }

    bool isActive() {
        std::lock_guard<std::mutex> lk(mtx_);
        return status_.active;
    }

private:
    std::mutex mtx_;
    UploadStatus status_;
    std::atomic<bool> cancel_{false};
    std::thread worker_;
};


enum class AppMode {
    FOLDER_PICKER,
    GALLERY
};

struct EraseDot {
    float x = 0.0f; // normalized [0..1] in image
    float y = 0.0f;
    float r = 0.045f; // normalized radius relative to min(w, h)
};

enum class EditTool {
    NONE,
    SPOT,
    CROP,
    DENOISE,
    ERASE,
    WB
};

// Non-destructive edit parameters for the current photo
struct EditState {
    bool autoLight = false;
    float autoGain = 1.0f;
    float autoBlack = 0.0f;
    float autoGamma = 1.0f;

    // Spot (radial dodge/burn) in normalized [0..1] image coordinates
    bool spotEnabled = false;
    float spotX = 0.5f;
    float spotY = 0.5f;
    float spotRadius = 0.22f; // fraction of min(w, h)
    float spotEV = 0.45f;     // -1.5 .. +1.5

    // Aspect-ratio-locked crop in normalized [0..1] image coordinates
    // Since cropScale <= 1.0 applies identically to width and height, aspect ratio ALWAYS equals original!
    bool cropEnabled = false;
    float cropX = 0.0f;       // 0 .. (1 - cropScale)
    float cropY = 0.0f;       // 0 .. (1 - cropScale)
    float cropScale = 1.0f;   // 0.20 .. 1.0

    // Edge-preserving Noise Reducer: 0=OFF, 1=LOW, 2=MED, 3=HIGH
    int noiseLevel = 0;

    // White Balance: wbMode 0=OFF, 1=AUTO, 2=COOL, 3=WARM, 4=CUSTOM
    int wbMode = 0;
    float wbTemp = 0.0f; // -50 .. +50 (Blue <-> Amber)
    float wbTint = 0.0f; // -30 .. +30 (Green <-> Magenta)
    float wbGainR = 1.0f;
    float wbGainG = 1.0f;
    float wbGainB = 1.0f;

    bool dirty = false;

    void reset() {
        autoLight = false;
        autoGain = 1.0f;
        autoBlack = 0.0f;
        autoGamma = 1.0f;
        spotEnabled = false;
        spotX = 0.5f;
        spotY = 0.5f;
        spotRadius = 0.22f;
        spotEV = 0.45f;
        cropEnabled = false;
        cropX = 0.0f;
        cropY = 0.0f;
        cropScale = 1.0f;
        noiseLevel = 0;
        wbMode = 0;
        wbTemp = 0.0f;
        wbTint = 0.0f;
        wbGainR = wbGainG = wbGainB = 1.0f;
        dirty = false;
    }

    bool hasEdits() const {
        return autoLight ||
               (spotEnabled && std::abs(spotEV) > 0.02f) ||
               (cropEnabled && cropScale < 0.995f) ||
               (noiseLevel > 0) ||
               (wbMode != 0 || std::abs(wbTemp) > 0.5f || std::abs(wbTint) > 0.5f);
    }

    void clampCrop() {
        cropScale = std::clamp(cropScale, 0.20f, 1.0f);
        cropX = std::clamp(cropX, 0.0f, 1.0f - cropScale);
        cropY = std::clamp(cropY, 0.0f, 1.0f - cropScale);
    }
};

enum class LoadKind {
    THUMB,
    PREVIEW,
    FULL_1TO1
};

struct LoadJob {
    std::string path;
    LoadKind kind = LoadKind::PREVIEW;
    int priority = 0;
    uint64_t generation = 0;
};

struct DecodedImage {
    std::string path;
    LoadKind kind = LoadKind::PREVIEW;
    uint64_t generation = 0;
    bool ok = false;
    int w = 0;
    int h = 0;
    int origW = 0;
    int origH = 0;
    int channels = 3; // 3 = RGB24, 4 = RGBA32
    std::vector<uint8_t> pixels;
};

struct TexEntry {
    SDL_Texture* tex = nullptr;
    int w = 0;
    int h = 0;
    int origW = 0;
    int origH = 0;
    int channels = 3;
    std::vector<uint8_t> cpuPixels; // kept for PREVIEW so real-time auto-light/spot is instant!
    Uint32 lastUsed = 0;
};

struct SaveResult {
    bool ok = false;
    std::string outPath;
    std::string shortName;
    int outW = 0;
    int outH = 0;
};

static std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static bool isJpegFile(const std::string& path) {
    auto dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = toLower(path.substr(dot));
    return (ext == ".jpg" || ext == ".jpeg");
}

static bool isPngFile(const std::string& path) {
    auto dot = path.rfind('.');
    if (dot == std::string::npos) return false;
    return toLower(path.substr(dot)) == ".png";
}

static bool isSupportedImage(const std::string& name) {
    auto dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = toLower(name.substr(dot));
    return (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp" || ext == ".webp");
}

static std::string formatSize(off_t bytes) {
    char buf[64];
    if (bytes < 1024) std::snprintf(buf, sizeof(buf), "%lld B", (long long)bytes);
    else if (bytes < 1024 * 1024) std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    else std::snprintf(buf, sizeof(buf), "%.2f MB", bytes / (1024.0 * 1024.0));
    return buf;
}

static std::string parentPath(const std::string& path) {
    if (path.empty() || path == "STORAGE://") return "STORAGE://";
    if (isDriveRootPath(path)) return "STORAGE://";
    std::string drv = getDrivePrefix(path);
    std::string p = path;
    if (p.back() == '/') p.pop_back();
    auto pos = p.rfind('/');
    if (pos == std::string::npos || pos < drv.size() - 1) return drv;
    return p.substr(0, pos + 1);
}

static std::string buildAutoSavePath(const std::string& origPath) {
    auto slash = origPath.rfind('/');
    std::string dir = (slash == std::string::npos) ? "sdmc:/" : origPath.substr(0, slash + 1);
    std::string fname = (slash == std::string::npos) ? origPath : origPath.substr(slash + 1);

    auto dot = fname.rfind('.');
    std::string stem = (dot == std::string::npos) ? fname : fname.substr(0, dot);
    std::string ext  = isPngFile(origPath) ? ".png" : ".jpg";

    for (int i = 1; i <= 9999; ++i) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "_%03d", i);
        std::string candidate = dir + stem + buf + ext;
        struct stat st{};
        if (stat(candidate.c_str(), &st) != 0) {
            return candidate;
        }
    }
    return dir + stem + "_001" + ext;
}

static bool g_usbReady = false;

static void scanDirectory(const std::string& dirPath,
                          std::vector<FileEntry>& allEntries,
                          std::vector<FileEntry>& imageEntries) {
    allEntries.clear();
    imageEntries.clear();

    if (dirPath == "STORAGE://") {
        FileEntry sd;
        sd.name = "microSD Card (sdmc:/)";
        sd.fullPath = "sdmc:/";
        sd.isDir = true;
        allEntries.push_back(sd);

        auto usbs = listMountedUsbDrives(g_usbReady);
        for (const auto& u : usbs) {
            FileEntry fe;
            fe.name = u.label;
            fe.fullPath = u.rootPath;
            fe.isDir = true;
            allEntries.push_back(fe);
        }
        return;
    }

    std::vector<FileEntry> dirs;
    DIR* dir = opendir(dirPath.c_str());
    if (dir) {
        struct dirent* ent;
        while ((ent = readdir(dir)) != nullptr) {
            std::string name = ent->d_name;
            if (name == "." || name == "..") continue;

            std::string full = dirPath;
            if (!full.empty() && full.back() != '/') full += '/';
            full += name;

            struct stat st{};
            bool isDir = false;
            int64_t fsize = 0;
            if (stat(full.c_str(), &st) == 0) {
                isDir = S_ISDIR(st.st_mode);
                fsize = st.st_size;
            } else {
                isDir = (ent->d_type == DT_DIR);
            }

            FileEntry fe;
            fe.name = name;
            fe.fullPath = full;
            fe.isDir = isDir;
            fe.size = fsize;

            if (fe.isDir) dirs.push_back(fe);
            else if (isSupportedImage(name)) imageEntries.push_back(fe);
        }
        closedir(dir);
    }

    auto cmp = [](const FileEntry& a, const FileEntry& b) {
        return toLower(a.name) < toLower(b.name);
    };
    std::sort(dirs.begin(), dirs.end(), cmp);
    std::sort(imageEntries.begin(), imageEntries.end(), cmp);

    if (dirPath != "STORAGE://") {
        FileEntry up;
        up.name = isDriveRootPath(dirPath) ? "..  (Switch Storage: SD / USB OTG)" : "..";
        up.fullPath = parentPath(dirPath);
        up.isDir = true;
        allEntries.push_back(up);
    }
    allEntries.insert(allEntries.end(), dirs.begin(), dirs.end());
    allEntries.insert(allEntries.end(), imageEntries.begin(), imageEntries.end());
}

static void downscaleBuffer(const uint8_t* src, int sw, int sh, int ch,
                            std::vector<uint8_t>& dst, int dw, int dh) {
    dst.resize(static_cast<size_t>(dw) * dh * ch);
    for (int y = 0; y < dh; ++y) {
        int sy = static_cast<int>((static_cast<int64_t>(y) * sh) / dh);
        const uint8_t* srow = src + static_cast<size_t>(sy) * sw * ch;
        uint8_t* drow = dst.data() + static_cast<size_t>(y) * dw * ch;
        for (int x = 0; x < dw; ++x) {
            int sx = static_cast<int>((static_cast<int64_t>(x) * sw) / dw);
            const uint8_t* sp = srow + static_cast<size_t>(sx) * ch;
            uint8_t* dp = drow + static_cast<size_t>(x) * ch;
            for (int c = 0; c < ch; ++c) dp[c] = sp[c];
        }
    }
}

// Compute natural Auto-Exposure & Auto-Tone parameters from luminance histogram
static void computeAutoLightParams(const uint8_t* pixels, int w, int h, int ch, EditState& ed) {
    if (!pixels || w <= 0 || h <= 0) return;
    int hist[256] = {0};
    int step = std::max(1, (w * h) / 60000);
    int total = 0;
    double sumY = 0.0;
    for (int i = 0; i < w * h; i += step) {
        const uint8_t* p = pixels + static_cast<size_t>(i) * ch;
        int y = (77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8;
        hist[y]++;
        sumY += y;
        total++;
    }
    if (total <= 0) return;

    int p1 = 0, p99 = 255;
    int acc = 0;
    for (int i = 0; i < 256; ++i) {
        acc += hist[i];
        if (acc >= total / 100) { p1 = i; break; }
    }
    acc = 0;
    for (int i = 255; i >= 0; --i) {
        acc += hist[i];
        if (acc >= total / 100) { p99 = i; break; }
    }

    float blackPt = std::min(static_cast<float>(p1) * 0.55f, 36.0f);
    float whitePt = std::max(static_cast<float>(p99), blackPt + 90.0f);
    float stretchGain = 250.0f / (whitePt - blackPt);
    stretchGain = std::clamp(stretchGain, 0.90f, 1.45f);

    float meanY = static_cast<float>(sumY / total);
    // Gentle midtone gamma lift for underexposed images, slight tame for bright ones
    float gamma = 1.0f;
    if (meanY < 115.0f) {
        gamma = std::clamp(0.72f + (meanY / 115.0f) * 0.28f, 0.72f, 1.0f);
    } else if (meanY > 155.0f) {
        gamma = std::clamp(1.0f + ((meanY - 155.0f) / 100.0f) * 0.22f, 1.0f, 1.22f);
    }

    ed.autoBlack = blackPt;
    ed.autoGain  = stretchGain;
    ed.autoGamma = gamma;
}


// Compute natural highlight-safe Gray-World Auto WB + Temperature/Tint gains
static void computeWhiteBalanceGains(const uint8_t* pixels, int w, int h, int ch, EditState& ed) {
    float gR = 1.0f, gG = 1.0f, gB = 1.0f;
    if (ed.wbMode == 1 && pixels && w > 0 && h > 0) {
        double sumR = 0.0, sumG = 0.0, sumB = 0.0;
        int64_t cnt = 0;
        int step = std::max(1, (w * h) / 60000);
        size_t total = static_cast<size_t>(w) * h;
        for (size_t i = 0; i < total; i += step) {
            const uint8_t* p = pixels + i * ch;
            int y = (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
            if (y >= 24 && y <= 235) {
                sumR += p[0];
                sumG += p[1];
                sumB += p[2];
                ++cnt;
            }
        }
        if (cnt > 64) {
            double avgR = std::max(1.0, sumR / cnt);
            double avgG = std::max(1.0, sumG / cnt);
            double avgB = std::max(1.0, sumB / cnt);
            double gray = (avgR + avgG + avgB) / 3.0;
            gR = std::clamp(static_cast<float>(gray / avgR), 0.78f, 1.28f);
            gG = std::clamp(static_cast<float>(gray / avgG), 0.85f, 1.18f);
            gB = std::clamp(static_cast<float>(gray / avgB), 0.78f, 1.28f);
        }
    }
    // Apply manual/preset Temperature (-50..+50) & Tint (-30..+30)
    float tMulR = 1.0f + ed.wbTemp * 0.0045f + ed.wbTint * 0.0018f;
    float tMulG = 1.0f - ed.wbTint * 0.0036f;
    float tMulB = 1.0f - ed.wbTemp * 0.0045f + ed.wbTint * 0.0018f;
    ed.wbGainR = std::clamp(gR * tMulR, 0.55f, 1.55f);
    ed.wbGainG = std::clamp(gG * tMulG, 0.65f, 1.45f);
    ed.wbGainB = std::clamp(gB * tMulB, 0.55f, 1.55f);
}

// Apply Auto-Light + White Balance (via 3x256-entry RGB LUT) + Spot Radial Dodge/Burn on RGB24/RGBA32 buffer
static void applyLightEdits(const uint8_t* src, uint8_t* dst, int w, int h, int ch, const EditState& ed) {
    uint8_t lutR[256], lutG[256], lutB[256];
    const bool doWB = (ed.wbMode != 0 || std::abs(ed.wbTemp) > 0.5f || std::abs(ed.wbTint) > 0.5f);
    const float gR = doWB ? ed.wbGainR : 1.0f;
    const float gG = doWB ? ed.wbGainG : 1.0f;
    const float gB = doWB ? ed.wbGainB : 1.0f;

    for (int i = 0; i < 256; ++i) {
        float base = static_cast<float>(i);
        if (ed.autoLight) {
            float v = (base - ed.autoBlack) * ed.autoGain / 255.0f;
            v = std::clamp(v, 0.0f, 1.0f);
            base = std::pow(v, ed.autoGamma) * 255.0f;
        }
        lutR[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(base * gR)), 0, 255));
        lutG[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(base * gG)), 0, 255));
        lutB[i] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(base * gB)), 0, 255));
    }

    const bool doSpot = ed.spotEnabled && std::abs(ed.spotEV) > 0.02f;
    const float cx = ed.spotX * w;
    const float cy = ed.spotY * h;
    const float rad = std::max(16.0f, ed.spotRadius * static_cast<float>(std::min(w, h)));
    const float invRad2 = 1.0f / (rad * rad);
    const float spotFactor = std::pow(2.0f, ed.spotEV) - 1.0f; // >0 brighten, <0 darken

    for (int y = 0; y < h; ++y) {
        const float dy = static_cast<float>(y) - cy;
        const float dy2 = dy * dy;
        const uint8_t* srow = src + static_cast<size_t>(y) * w * ch;
        uint8_t* drow = dst + static_cast<size_t>(y) * w * ch;

        for (int x = 0; x < w; ++x) {
            const uint8_t* sp = srow + static_cast<size_t>(x) * ch;
            uint8_t* dp = drow + static_cast<size_t>(x) * ch;

            uint8_t r = lutR[sp[0]];
            uint8_t g = lutG[sp[1]];
            uint8_t b = lutB[sp[2]];

            if (doSpot) {
                float dx = static_cast<float>(x) - cx;
                float dist2 = dx * dx + dy2;
                float norm2 = dist2 * invRad2;
                if (norm2 < 2.25f) {
                    // Smooth Gaussian-like radial feather (zero hard edges)
                    float wgt = std::exp(-norm2 * 1.6f);
                    float mul = 1.0f + spotFactor * wgt;
                    r = static_cast<uint8_t>(std::clamp(static_cast<int>(r * mul), 0, 255));
                    g = static_cast<uint8_t>(std::clamp(static_cast<int>(g * mul), 0, 255));
                    b = static_cast<uint8_t>(std::clamp(static_cast<int>(b * mul), 0, 255));
                }
            }
            dp[0] = r;
            dp[1] = g;
            dp[2] = b;
            if (ch == 4) dp[3] = sp[3];
        }
    }
}


// Fast edge-preserving bilateral Noise Reducer (separates luma edge threshold & smooths color/luma noise)
static void applyNoiseReduction(uint8_t* buf, int w, int h, int ch, int level) {
    if (level <= 0 || w < 3 || h < 3) return;
    int passes = (level == 1) ? 1 : ((level == 2) ? 2 : 3);
    float sigma = (level == 1) ? 18.0f : ((level == 2) ? 28.0f : 42.0f);
    float inv2s2 = 1.0f / (2.0f * sigma * sigma);

    int wLut[256];
    for (int d = 0; d < 256; ++d) {
        wLut[d] = std::max(1, static_cast<int>(std::round(256.0f * std::exp(-(d * d) * inv2s2))));
    }

    std::vector<uint8_t> tmp(static_cast<size_t>(w) * h * ch);
    for (int pass = 0; pass < passes; ++pass) {
        std::memcpy(tmp.data(), buf, tmp.size());
        for (int y = 1; y < h - 1; ++y) {
            const uint8_t* rPrev = tmp.data() + static_cast<size_t>(y - 1) * w * ch;
            const uint8_t* rCurr = tmp.data() + static_cast<size_t>(y) * w * ch;
            const uint8_t* rNext = tmp.data() + static_cast<size_t>(y + 1) * w * ch;
            uint8_t* dRow = buf + static_cast<size_t>(y) * w * ch;

            for (int x = 1; x < w - 1; ++x) {
                const uint8_t* c = rCurr + static_cast<size_t>(x) * ch;
                int cY = (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8;

                // Center pixel has spatial weight 4; 4-neighbors weight 2; diagonals weight 1
                int sumR = c[0] * 1024;
                int sumG = c[1] * 1024;
                int sumB = c[2] * 1024;
                int sumW = 1024;

                const uint8_t* nbs[8] = {
                    rCurr + static_cast<size_t>(x - 1) * ch,
                    rCurr + static_cast<size_t>(x + 1) * ch,
                    rPrev + static_cast<size_t>(x) * ch,
                    rNext + static_cast<size_t>(x) * ch,
                    rPrev + static_cast<size_t>(x - 1) * ch,
                    rPrev + static_cast<size_t>(x + 1) * ch,
                    rNext + static_cast<size_t>(x - 1) * ch,
                    rNext + static_cast<size_t>(x + 1) * ch
                };
                static constexpr int spW[8] = {2, 2, 2, 2, 1, 1, 1, 1};

                for (int k = 0; k < 8; ++k) {
                    const uint8_t* p = nbs[k];
                    int pY = (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
                    int diff = std::abs(pY - cY);
                    int wgt = wLut[diff] * spW[k];
                    sumR += p[0] * wgt;
                    sumG += p[1] * wgt;
                    sumB += p[2] * wgt;
                    sumW += wgt;
                }

                uint8_t* dp = dRow + static_cast<size_t>(x) * ch;
                dp[0] = static_cast<uint8_t>(sumR / sumW);
                dp[1] = static_cast<uint8_t>(sumG / sumW);
                dp[2] = static_cast<uint8_t>(sumB / sumW);
                if (ch == 4) dp[3] = c[3];
            }
        }
    }
}

// Bilinear crop + resample back to exact original resolution (origW x origH)
static void cropAndResampleSameRes(const uint8_t* src, int w, int h, int ch,
                                   float cropX, float cropY, float cropScale,
                                   std::vector<uint8_t>& out) {
    out.resize(static_cast<size_t>(w) * h * ch);
    float sx0 = cropX * w;
    float sy0 = cropY * h;
    float sw  = cropScale * w;
    float sh  = cropScale * h;

    for (int y = 0; y < h; ++y) {
        float fy = sy0 + (static_cast<float>(y) + 0.5f) * (sh / h) - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, h - 1);
        int y1 = std::min(y0 + 1, h - 1);
        float wy = std::clamp(fy - y0, 0.0f, 1.0f);

        const uint8_t* row0 = src + static_cast<size_t>(y0) * w * ch;
        const uint8_t* row1 = src + static_cast<size_t>(y1) * w * ch;
        uint8_t* drow = out.data() + static_cast<size_t>(y) * w * ch;

        for (int x = 0; x < w; ++x) {
            float fx = sx0 + (static_cast<float>(x) + 0.5f) * (sw / w) - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, w - 1);
            int x1 = std::min(x0 + 1, w - 1);
            float wx = std::clamp(fx - x0, 0.0f, 1.0f);

            const uint8_t* p00 = row0 + static_cast<size_t>(x0) * ch;
            const uint8_t* p10 = row0 + static_cast<size_t>(x1) * ch;
            const uint8_t* p01 = row1 + static_cast<size_t>(x0) * ch;
            const uint8_t* p11 = row1 + static_cast<size_t>(x1) * ch;
            uint8_t* dp = drow + static_cast<size_t>(x) * ch;

            for (int c = 0; c < ch; ++c) {
                float top = p00[c] + (p10[c] - p00[c]) * wx;
                float bot = p01[c] + (p11[c] - p01[c]) * wx;
                dp[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(top + (bot - top) * wy)), 0, 255));
            }
        }
    }
}

struct SafeJpegError {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

static void safeJpegErrorExit(j_common_ptr cinfo) {
    auto* myerr = reinterpret_cast<SafeJpegError*>(cinfo->err);
    longjmp(myerr->setjmp_buffer, 1);
}

static bool saveJpegRGB24(const std::string& outPath, const uint8_t* rgb, int w, int h, int quality = 95) {
    FILE* fp = std::fopen(outPath.c_str(), "wb");
    if (!fp) return false;

    std::vector<char> ioBuf(65536);
    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

    struct jpeg_compress_struct cinfo{};
    SafeJpegError jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safeJpegErrorExit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_compress(&cinfo);
        std::fclose(fp);
        return false;
    }

    jpeg_create_compress(&cinfo);
    jpeg_stdio_dest(&cinfo, fp);
    cinfo.image_width = static_cast<JDIMENSION>(w);
    cinfo.image_height = static_cast<JDIMENSION>(h);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    if (cinfo.comp_info) {
        cinfo.comp_info[0].h_samp_factor = 1;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;
    }
    cinfo.dct_method = JDCT_ISLOW;
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    size_t rowStride = static_cast<size_t>(w) * 3;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW rowPtr = const_cast<JSAMPROW>(rgb + static_cast<size_t>(cinfo.next_scanline) * rowStride);
        jpeg_write_scanlines(&cinfo, &rowPtr, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    std::fclose(fp);
    return true;
}

static bool decodeJpegFromMemory(const uint8_t* data, size_t len, int maxW, int maxH, DecodedImage& out) {
    if (!data || len < 64) return false;

    struct jpeg_decompress_struct cinfo{};
    SafeJpegError jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safeJpegErrorExit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(len));
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    if (cinfo.image_width < 64 || cinfo.image_height < 48) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    unsigned int denom = 1;
    if (maxW > 0 && maxH > 0) {
        for (unsigned int d : {8u, 4u, 2u}) {
            if ((cinfo.image_width / d) >= static_cast<unsigned int>(maxW) ||
                (cinfo.image_height / d) >= static_cast<unsigned int>(maxH)) {
                denom = d;
                break;
            }
        }
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = denom;
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;

    jpeg_start_decompress(&cinfo);
    int dw = static_cast<int>(cinfo.output_width);
    int dh = static_cast<int>(cinfo.output_height);
    if (dw <= 0 || dh <= 0 || cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(dw) * dh * 3);
    size_t rowStride = static_cast<size_t>(dw) * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW rowPtr = raw.data() + static_cast<size_t>(cinfo.output_scanline) * rowStride;
        jpeg_read_scanlines(&cinfo, &rowPtr, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    if (maxW > 0 && maxH > 0 && (dw > maxW || dh > maxH)) {
        float sc = std::min(static_cast<float>(maxW) / dw, static_cast<float>(maxH) / dh);
        int fw = std::max(1, static_cast<int>(std::round(dw * sc)));
        int fh = std::max(1, static_cast<int>(std::round(dh * sc)));
        downscaleBuffer(raw.data(), dw, dh, 3, out.pixels, fw, fh);
        out.w = fw;
        out.h = fh;
    } else {
        out.pixels = std::move(raw);
        out.w = dw;
        out.h = dh;
    }
    out.channels = 3;
    out.ok = true;
    return true;
}

static bool tryDecodeExifThumbnail(const std::string& path, DecodedImage& out) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    static constexpr size_t MAX_HDR = 98304;
    std::vector<uint8_t> buf(MAX_HDR);
    size_t n = std::fread(buf.data(), 1, MAX_HDR, fp);
    std::fclose(fp);

    if (n < 32 || buf[0] != 0xFF || buf[1] != 0xD8) return false;

    size_t pos = 2;
    while (pos + 4 < n) {
        if (buf[pos] != 0xFF) break;
        while (pos < n && buf[pos] == 0xFF) ++pos;
        if (pos >= n) break;
        uint8_t marker = buf[pos++];
        if (marker == 0xDA || marker == 0xD9) break;
        if (pos + 2 > n) break;

        uint16_t segLen = static_cast<uint16_t>((buf[pos] << 8) | buf[pos + 1]);
        if (segLen < 2 || pos + segLen > n) break;

        if (marker == 0xE1 && segLen > 20 && std::memcmp(&buf[pos + 2], "Exif\0\0", 6) == 0) {
            size_t segStart = pos + 8;
            size_t segEnd = pos + segLen;
            size_t soi = 0;
            for (size_t i = segStart; i + 3 < segEnd; ++i) {
                if (buf[i] == 0xFF && buf[i + 1] == 0xD8 && buf[i + 2] == 0xFF) {
                    soi = i;
                    break;
                }
            }
            if (soi > 0) {
                size_t eoi = 0;
                for (size_t i = segEnd - 2; i > soi + 2; --i) {
                    if (buf[i] == 0xFF && buf[i + 1] == 0xD9) {
                        eoi = i + 2;
                        break;
                    }
                }
                if (eoi > soi + 64) {
                    if (decodeJpegFromMemory(&buf[soi], eoi - soi, THUMB_W, THUMB_H, out)) {
                        return true;
                    }
                }
            }
        }
        pos += segLen;
    }
    return false;
}

static bool decodeJpegFast(const std::string& path, int maxW, int maxH, bool fastQuality, DecodedImage& out) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    std::vector<char> ioBuf(65536);
    std::setvbuf(fp, ioBuf.data(), _IOFBF, ioBuf.size());

    struct jpeg_decompress_struct cinfo{};
    SafeJpegError jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safeJpegErrorExit;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }

    out.origW = static_cast<int>(cinfo.image_width);
    out.origH = static_cast<int>(cinfo.image_height);

    unsigned int denom = 1;
    if (maxW > 0 && maxH > 0) {
        for (unsigned int d : {8u, 4u, 2u}) {
            if ((cinfo.image_width / d) >= static_cast<unsigned int>(maxW) ||
                (cinfo.image_height / d) >= static_cast<unsigned int>(maxH)) {
                denom = d;
                break;
            }
        }
    }
    cinfo.scale_num = 1;
    cinfo.scale_denom = denom;
    cinfo.out_color_space = JCS_RGB;
    if (fastQuality) {
        cinfo.dct_method = JDCT_IFAST;
        cinfo.do_fancy_upsampling = FALSE;
    } else {
        cinfo.dct_method = JDCT_ISLOW;
        cinfo.do_fancy_upsampling = TRUE;
    }

    jpeg_start_decompress(&cinfo);

    int dw = static_cast<int>(cinfo.output_width);
    int dh = static_cast<int>(cinfo.output_height);
    if (dw <= 0 || dh <= 0 || cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        std::fclose(fp);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(dw) * dh * 3);
    size_t rowStride = static_cast<size_t>(dw) * 3;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW rowPtr = raw.data() + static_cast<size_t>(cinfo.output_scanline) * rowStride;
        jpeg_read_scanlines(&cinfo, &rowPtr, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    std::fclose(fp);

    if (maxW > 0 && maxH > 0 && (dw > maxW || dh > maxH)) {
        float sc = std::min(static_cast<float>(maxW) / dw, static_cast<float>(maxH) / dh);
        int fw = std::max(1, static_cast<int>(std::round(dw * sc)));
        int fh = std::max(1, static_cast<int>(std::round(dh * sc)));
        downscaleBuffer(raw.data(), dw, dh, 3, out.pixels, fw, fh);
        out.w = fw;
        out.h = fh;
    } else {
        out.pixels = std::move(raw);
        out.w = dw;
        out.h = dh;
    }
    out.channels = 3;
    out.ok = true;
    return true;
}

static bool decodeGenericImage(const std::string& path, int maxW, int maxH, DecodedImage& out) {
    SDL_Surface* raw = IMG_Load(path.c_str());
    if (!raw) return false;
    SDL_Surface* conv = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(raw);
    if (!conv) return false;

    out.origW = conv->w;
    out.origH = conv->h;
    int sw = conv->w;
    int sh = conv->h;

    if (maxW > 0 && maxH > 0 && (sw > maxW || sh > maxH)) {
        float sc = std::min(static_cast<float>(maxW) / sw, static_cast<float>(maxH) / sh);
        int fw = std::max(1, static_cast<int>(std::round(sw * sc)));
        int fh = std::max(1, static_cast<int>(std::round(sh * sc)));
        std::vector<uint8_t> tight(static_cast<size_t>(sw) * sh * 4);
        for (int y = 0; y < sh; ++y) {
            std::memcpy(tight.data() + static_cast<size_t>(y) * sw * 4,
                        static_cast<const uint8_t*>(conv->pixels) + static_cast<size_t>(y) * conv->pitch,
                        static_cast<size_t>(sw) * 4);
        }
        downscaleBuffer(tight.data(), sw, sh, 4, out.pixels, fw, fh);
        out.w = fw;
        out.h = fh;
    } else {
        out.pixels.resize(static_cast<size_t>(sw) * sh * 4);
        for (int y = 0; y < sh; ++y) {
            std::memcpy(out.pixels.data() + static_cast<size_t>(y) * sw * 4,
                        static_cast<const uint8_t*>(conv->pixels) + static_cast<size_t>(y) * conv->pitch,
                        static_cast<size_t>(sw) * 4);
        }
        out.w = sw;
        out.h = sh;
    }
    SDL_FreeSurface(conv);
    out.channels = 4;
    out.ok = true;
    return true;
}

static DecodedImage runDecodeJob(const LoadJob& job) {
    DecodedImage out;
    out.path = job.path;
    out.kind = job.kind;
    out.generation = job.generation;

    if (job.kind == LoadKind::THUMB) {
        if (isJpegFile(job.path)) {
            if (tryDecodeExifThumbnail(job.path, out)) return out;
            if (decodeJpegFast(job.path, THUMB_W, THUMB_H, true, out)) return out;
        }
        decodeGenericImage(job.path, THUMB_W, THUMB_H, out);
        return out;
    }

    int maxW = (job.kind == LoadKind::PREVIEW) ? 1024 : 0;
    int maxH = (job.kind == LoadKind::PREVIEW) ? 560  : 0;
    bool fastQ = (job.kind == LoadKind::PREVIEW);

    if (isJpegFile(job.path)) {
        if (decodeJpegFast(job.path, maxW, maxH, fastQ, out)) return out;
    }
    decodeGenericImage(job.path, maxW, maxH, out);
    return out;
}

// Full-Resolution Auto-Save Worker (preserves exact original pixel resolution!)
static SaveResult runFullResSave(const std::string& origPath, const EditState& ed) {
    SaveResult res;
    DecodedImage full;
    bool ok = false;
    if (isJpegFile(origPath)) {
        ok = decodeJpegFast(origPath, 0, 0, false, full);
    }
    if (!ok) {
        ok = decodeGenericImage(origPath, 0, 0, full);
    }
    if (!ok || full.pixels.empty() || full.w <= 0 || full.h <= 0) {
        return res;
    }

    // 1. Apply Auto-Light + White Balance + Spot Light at full original resolution
    EditState saveEd = ed;
    bool hasWB = (saveEd.wbMode != 0 || std::abs(saveEd.wbTemp) > 0.5f || std::abs(saveEd.wbTint) > 0.5f);
    if (hasWB) {
        computeWhiteBalanceGains(full.pixels.data(), full.w, full.h, full.channels, saveEd);
    }
    if (saveEd.autoLight || hasWB || (saveEd.spotEnabled && std::abs(saveEd.spotEV) > 0.02f)) {
        applyLightEdits(full.pixels.data(), full.pixels.data(), full.w, full.h, full.channels, saveEd);
    }

    // 1b. Apply Edge-Preserving Noise Reduction at full original resolution
    if (ed.noiseLevel > 0) {
        applyNoiseReduction(full.pixels.data(), full.w, full.h, full.channels, ed.noiseLevel);
    }

    // 2. Apply Aspect-Locked Crop & resample back to exact original resolution (origW x origH)
    std::vector<uint8_t> finalPixels;
    const uint8_t* savePtr = full.pixels.data();
    if (ed.cropEnabled && ed.cropScale < 0.995f) {
        cropAndResampleSameRes(full.pixels.data(), full.w, full.h, full.channels,
                               ed.cropX, ed.cropY, ed.cropScale, finalPixels);
        savePtr = finalPixels.data();
    }

    // Overwrite original file safely (write temp file at Q98 4:4:4 -> atomic replace; no duplicate kept)
    res.outPath = origPath;
    std::string tmpPath = origPath + ".photoup_tmp";
    auto slash = res.outPath.rfind('/');
    res.shortName = (slash == std::string::npos) ? res.outPath : res.outPath.substr(slash + 1);
    res.outW = full.w;
    res.outH = full.h;

    bool wroteOk = false;
    if (isPngFile(origPath)) {
        Uint32 fmt = (full.channels == 3) ? SDL_PIXELFORMAT_RGB24 : SDL_PIXELFORMAT_RGBA32;
        SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
            const_cast<uint8_t*>(savePtr), full.w, full.h, full.channels * 8, full.w * full.channels, fmt
        );
        if (surf) {
            wroteOk = (IMG_SavePNG(surf, tmpPath.c_str()) == 0);
            SDL_FreeSurface(surf);
        }
    } else {
        if (full.channels == 3) {
            wroteOk = saveJpegRGB24(tmpPath, savePtr, full.w, full.h, 98);
        } else {
            std::vector<uint8_t> rgb24(static_cast<size_t>(full.w) * full.h * 3);
            for (size_t i = 0, n = static_cast<size_t>(full.w) * full.h; i < n; ++i) {
                rgb24[i * 3 + 0] = savePtr[i * 4 + 0];
                rgb24[i * 3 + 1] = savePtr[i * 4 + 1];
                rgb24[i * 3 + 2] = savePtr[i * 4 + 2];
            }
            wroteOk = saveJpegRGB24(tmpPath, rgb24.data(), full.w, full.h, 98);
        }
    }
    if (wroteOk) {
        std::remove(origPath.c_str());
        res.ok = (std::rename(tmpPath.c_str(), origPath.c_str()) == 0);
        if (!res.ok) std::remove(tmpPath.c_str());
    } else {
        std::remove(tmpPath.c_str());
        res.ok = false;
    }
    return res;
}

class AsyncImageLoader {
public:
    AsyncImageLoader() {
        for (int i = 0; i < NUM_WORKERS; ++i) {
            workers_.emplace_back([this]() { workerLoop(); });
        }
    }

    ~AsyncImageLoader() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
    }

    void cancelAll() {
        std::lock_guard<std::mutex> lk(mtx_);
        ++generation_;
        queue_.clear();
        inFlight_.clear();
        completed_.clear();
    }

    bool isBusy() {
        std::lock_guard<std::mutex> lk(mtx_);
        return !queue_.empty() || activeWorkers_ > 0;
    }

    void request(const std::string& path, LoadKind kind, int priority) {
        std::string key = makeKey(path, kind);
        std::lock_guard<std::mutex> lk(mtx_);
        if (inFlight_.count(key)) {
            for (auto& j : queue_) {
                if (j.path == path && j.kind == kind && priority > j.priority) {
                    j.priority = priority;
                }
            }
            return;
        }
        inFlight_.insert(key);
        queue_.push_back({path, kind, priority, generation_.load()});
        cv_.notify_one();
    }

    bool pollCompleted(DecodedImage& out) {
        std::lock_guard<std::mutex> lk(mtx_);
        while (!completed_.empty()) {
            out = std::move(completed_.front());
            completed_.pop_front();
            inFlight_.erase(makeKey(out.path, out.kind));
            if (out.generation == generation_.load()) {
                return true;
            }
        }
        return false;
    }

private:
    static std::string makeKey(const std::string& path, LoadKind kind) {
        return std::to_string(static_cast<int>(kind)) + "|" + path;
    }

    void workerLoop() {
        while (true) {
            LoadJob job;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [this]() { return stop_ || !queue_.empty(); });
                if (stop_) return;

                auto best = queue_.begin();
                for (auto it = queue_.begin(); it != queue_.end(); ++it) {
                    if (it->priority > best->priority) best = it;
                }
                job = *best;
                queue_.erase(best);
                ++activeWorkers_;
            }

            if (job.generation != generation_.load()) {
                std::lock_guard<std::mutex> lk(mtx_);
                inFlight_.erase(makeKey(job.path, job.kind));
                --activeWorkers_;
                continue;
            }

            DecodedImage result = runDecodeJob(job);

            {
                std::lock_guard<std::mutex> lk(mtx_);
                --activeWorkers_;
                if (result.generation == generation_.load()) {
                    completed_.push_back(std::move(result));
                } else {
                    inFlight_.erase(makeKey(job.path, job.kind));
                }
            }
        }
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<LoadJob> queue_;
    std::unordered_set<std::string> inFlight_;
    std::deque<DecodedImage> completed_;
    std::atomic<uint64_t> generation_{1};
    int activeWorkers_ = 0;
    bool stop_ = false;
    std::vector<std::thread> workers_;
};


static bool base64Decode(const std::string& in, std::vector<uint8_t>& out) {
    static const int8_t T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    out.clear();
    out.reserve((in.size() * 3) / 4);
    int val = 0, valb = -8;
    for (unsigned char c : in) {
        if (c == '=') break;
        int d = T[c];
        if (d < 0) continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return !out.empty();
}

static bool encodeJpegRGB24ToMemory(const uint8_t* rgb, int w, int h, int quality, std::vector<uint8_t>& out) {
    jpeg_compress_struct cinfo;
    SafeJpegError jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = safeJpegErrorExit;
    unsigned char* memBuf = nullptr;
    unsigned long memSize = 0;

    if (setjmp(jerr.setjmp_buffer)) {
        jpeg_destroy_compress(&cinfo);
        if (memBuf) std::free(memBuf);
        return false;
    }

    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &memBuf, &memSize);
    cinfo.image_width = w;
    cinfo.image_height = h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = const_cast<JSAMPROW>(rgb + static_cast<size_t>(cinfo.next_scanline) * w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    if (!memBuf || memSize == 0) {
        if (memBuf) std::free(memBuf);
        return false;
    }
    out.assign(memBuf, memBuf + memSize);
    std::free(memBuf);
    return true;
}

static void resizeRGB24Bilinear(const uint8_t* src, int sw, int sh, int sch,
                                uint8_t* dst, int dw, int dh) {
    for (int y = 0; y < dh; ++y) {
        float fy = (static_cast<float>(y) + 0.5f) * (static_cast<float>(sh) / dh) - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, sh - 1);
        int y1 = std::min(y0 + 1, sh - 1);
        float wy = std::clamp(fy - y0, 0.0f, 1.0f);
        const uint8_t* r0 = src + static_cast<size_t>(y0) * sw * sch;
        const uint8_t* r1 = src + static_cast<size_t>(y1) * sw * sch;
        uint8_t* drow = dst + static_cast<size_t>(y) * dw * 3;
        for (int x = 0; x < dw; ++x) {
            float fx = (static_cast<float>(x) + 0.5f) * (static_cast<float>(sw) / dw) - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, sw - 1);
            int x1 = std::min(x0 + 1, sw - 1);
            float wx = std::clamp(fx - x0, 0.0f, 1.0f);
            const uint8_t* p00 = r0 + static_cast<size_t>(x0) * sch;
            const uint8_t* p10 = r0 + static_cast<size_t>(x1) * sch;
            const uint8_t* p01 = r1 + static_cast<size_t>(x0) * sch;
            const uint8_t* p11 = r1 + static_cast<size_t>(x1) * sch;
            uint8_t* dp = drow + static_cast<size_t>(x) * 3;
            for (int c = 0; c < 3; ++c) {
                float top = p00[c] + (p10[c] - p00[c]) * wx;
                float bot = p01[c] + (p11[c] - p01[c]) * wx;
                dp[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(top + (bot - top) * wy)), 0, 255));
            }
        }
    }
}

static bool extractInlineImageBase64(const std::string& json, std::string& outB64) {
    size_t pos = json.find("\"inlineData\"");
    if (pos == std::string::npos) pos = json.find("\"inline_data\"");
    if (pos == std::string::npos) return false;
    size_t dkey = json.find("\"data\"", pos);
    if (dkey == std::string::npos) return false;
    size_t colon = json.find(':', dkey + 6);
    if (colon == std::string::npos) return false;
    size_t q1 = json.find('"', colon + 1);
    if (q1 == std::string::npos) return false;
    size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 <= q1 + 16) return false;
    outB64 = json.substr(q1 + 1, q2 - q1 - 1);
    return true;
}

struct GeminiEraseResult {
    bool ok = false;
    std::string outPath;
    std::string shortName;
    std::string errorMsg;
    int outW = 0;
    int outH = 0;
};

static size_t curlWriteStr(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(static_cast<const char*>(ptr), size * nmemb);
    return size * nmemb;
}

static GeminiEraseResult runGeminiEraseJob(const std::string& apiKey,
                                           const std::string& origPath,
                                           const std::vector<EraseDot>& strokes) {
    GeminiEraseResult res;
    if (apiKey.empty()) {
        res.errorMsg = "Gemini API Key not set (open SET)";
        return res;
    }
    if (strokes.empty()) {
        res.errorMsg = "Highlight an area to remove first";
        return res;
    }

    // 1. Decode full-res original photo
    DecodedImage full;
    bool ok = isJpegFile(origPath) ? decodeJpegFast(origPath, 0, 0, false, full) : false;
    if (!ok) ok = decodeGenericImage(origPath, 0, 0, full);
    if (!ok || full.pixels.empty() || full.w <= 0 || full.h <= 0) {
        res.errorMsg = "Failed to read original photo";
        return res;
    }

    // 2. Downscale a working copy (max 1536px long edge) for fast Gemini API transfer
    int maxDim = std::max(full.w, full.h);
    float scale = (maxDim > 1536) ? (1536.0f / static_cast<float>(maxDim)) : 1.0f;
    int gw = std::max(64, static_cast<int>(std::round(full.w * scale)));
    int gh = std::max(64, static_cast<int>(std::round(full.h * scale)));

    std::vector<uint8_t> cleanSmall(static_cast<size_t>(gw) * gh * 3);
    resizeRGB24Bilinear(full.pixels.data(), full.w, full.h, full.channels, cleanSmall.data(), gw, gh);

    // 3. Paint bright red highlight guide onto a second copy
    std::vector<uint8_t> guideSmall = cleanSmall;
    int minSmall = std::min(gw, gh);
    for (const auto& dot : strokes) {
        int cx = static_cast<int>(std::round(dot.x * gw));
        int cy = static_cast<int>(std::round(dot.y * gh));
        int rad = std::max(6, static_cast<int>(std::round(dot.r * minSmall)));
        int r2 = rad * rad;
        int y0 = std::max(0, cy - rad), y1 = std::min(gh - 1, cy + rad);
        int x0 = std::max(0, cx - rad), x1 = std::min(gw - 1, cx + rad);
        for (int y = y0; y <= y1; ++y) {
            int dy = y - cy;
            uint8_t* row = guideSmall.data() + static_cast<size_t>(y) * gw * 3;
            for (int x = x0; x <= x1; ++x) {
                int dx = x - cx;
                if (dx * dx + dy * dy <= r2) {
                    uint8_t* p = row + static_cast<size_t>(x) * 3;
                    p[0] = 255;
                    p[1] = static_cast<uint8_t>(p[1] / 5);
                    p[2] = static_cast<uint8_t>(p[2] / 5);
                }
            }
        }
    }

    std::vector<uint8_t> jpgClean, jpgGuide;
    if (!encodeJpegRGB24ToMemory(cleanSmall.data(), gw, gh, 88, jpgClean) ||
        !encodeJpegRGB24ToMemory(guideSmall.data(), gw, gh, 88, jpgGuide)) {
        res.errorMsg = "JPEG encode failed";
        return res;
    }

    std::string b64Clean = base64Encode(jpgClean.data(), jpgClean.size());
    std::string b64Guide = base64Encode(jpgGuide.data(), jpgGuide.size());

    // 4. Build Gemini REST generateContent request JSON
    std::string body;
    body.reserve(b64Clean.size() + b64Guide.size() + 1024);
    body += "{\"contents\":[{\"role\":\"user\",\"parts\":[";
    body += "{\"inlineData\":{\"mimeType\":\"image/jpeg\",\"data\":\"";
    body += b64Clean;
    body += "\"}},{\"inlineData\":{\"mimeType\":\"image/jpeg\",\"data\":\"";
    body += b64Guide;
    body += "\"}},{\"text\":\"The first image is the original photo. The second image marks the exact person(s) or object(s) to remove with bright red brush strokes. Remove everything highlighted in bright red cleanly and completely from the first image, reconstructing natural background, lighting, shadows, and textures to match the scene. Keep the rest of the image identical and preserve exact framing and aspect ratio.\"}";
    body += "]}],\"generationConfig\":{\"responseModalities\":[\"IMAGE\"]}}";

    CURL* curl = curl_easy_init();
    if (!curl) {
        res.errorMsg = "CURL init failed";
        return res;
    }

    std::string resp;
    const char* endpoint = "https://generativelanguage.googleapis.com/v1beta/models/gemini-2.5-flash-image:generateContent";
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    std::string keyHdr = "x-goog-api-key: " + apiKey;
    headers = curl_slist_append(headers, keyHdr.c_str());

    curl_easy_setopt(curl, CURLOPT_URL, endpoint);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteStr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);

    CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        res.errorMsg = "Network error (check Wi-Fi)";
        return res;
    }
    if (httpCode < 200 || httpCode >= 300) {
        char ebuf[96];
        std::snprintf(ebuf, sizeof(ebuf), "Gemini API HTTP %ld (check API Key/Quota)", httpCode);
        res.errorMsg = ebuf;
        return res;
    }

    // 5. Extract & decode returned image
    std::string outB64;
    if (!extractInlineImageBase64(resp, outB64)) {
        res.errorMsg = "Gemini returned no image";
        return res;
    }
    std::vector<uint8_t> imgBytes;
    if (!base64Decode(outB64, imgBytes)) {
        res.errorMsg = "Base64 decode failed";
        return res;
    }

    SDL_RWops* rw = SDL_RWFromConstMem(imgBytes.data(), static_cast<int>(imgBytes.size()));
    SDL_Surface* rawSurf = rw ? IMG_Load_RW(rw, 1) : nullptr;
    if (!rawSurf) {
        res.errorMsg = "Failed to decode Gemini image";
        return res;
    }
    SDL_Surface* rgbSurf = SDL_ConvertSurfaceFormat(rawSurf, SDL_PIXELFORMAT_RGB24, 0);
    SDL_FreeSurface(rawSurf);
    if (!rgbSurf) {
        res.errorMsg = "Surface format convert failed";
        return res;
    }

    // 6. Resample Gemini output to full original resolution & soft-blend inside dilated highlight mask
    //    so unhighlighted areas preserve 100% original full-resolution camera detail!
    std::vector<uint8_t> gemFull(static_cast<size_t>(full.w) * full.h * 3);
    resizeRGB24Bilinear(static_cast<const uint8_t*>(rgbSurf->pixels), rgbSurf->w, rgbSurf->h, 3,
                        gemFull.data(), full.w, full.h);
    SDL_FreeSurface(rgbSurf);

    // Build feathered mask at working resolution (gw x gh) and apply smoothly at full resolution
    std::vector<uint8_t> maskSmall(static_cast<size_t>(gw) * gh, 0);
    for (const auto& dot : strokes) {
        int cx = static_cast<int>(std::round(dot.x * gw));
        int cy = static_cast<int>(std::round(dot.y * gh));
        float innerR = std::max(8.0f, dot.r * minSmall * 1.15f);
        float outerR = innerR * 1.45f;
        int ir = static_cast<int>(std::ceil(outerR));
        int y0 = std::max(0, cy - ir), y1 = std::min(gh - 1, cy + ir);
        int x0 = std::max(0, cx - ir), x1 = std::min(gw - 1, cx + ir);
        for (int y = y0; y <= y1; ++y) {
            float dy = static_cast<float>(y - cy);
            uint8_t* mrow = maskSmall.data() + static_cast<size_t>(y) * gw;
            for (int x = x0; x <= x1; ++x) {
                float dx = static_cast<float>(x - cx);
                float dist = std::sqrt(dx * dx + dy * dy);
                if (dist <= innerR) {
                    mrow[x] = 255;
                } else if (dist < outerR) {
                    float t = 1.0f - (dist - innerR) / (outerR - innerR);
                    uint8_t a = static_cast<uint8_t>(std::clamp(static_cast<int>(std::round(t * 255.0f)), 0, 255));
                    if (a > mrow[x]) mrow[x] = a;
                }
            }
        }
    }

    std::vector<uint8_t> outRgb(static_cast<size_t>(full.w) * full.h * 3);
    for (int y = 0; y < full.h; ++y) {
        int my = std::clamp((y * gh) / full.h, 0, gh - 1);
        const uint8_t* mrow = maskSmall.data() + static_cast<size_t>(my) * gw;
        const uint8_t* srow = full.pixels.data() + static_cast<size_t>(y) * full.w * full.channels;
        const uint8_t* grow = gemFull.data() + static_cast<size_t>(y) * full.w * 3;
        uint8_t* drow = outRgb.data() + static_cast<size_t>(y) * full.w * 3;
        for (int x = 0; x < full.w; ++x) {
            int mx = std::clamp((x * gw) / full.w, 0, gw - 1);
            int a = mrow[mx];
            const uint8_t* sp = srow + static_cast<size_t>(x) * full.channels;
            const uint8_t* gp = grow + static_cast<size_t>(x) * 3;
            uint8_t* dp = drow + static_cast<size_t>(x) * 3;
            if (a == 0) {
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
            } else if (a == 255) {
                dp[0] = gp[0]; dp[1] = gp[1]; dp[2] = gp[2];
            } else {
                int inv = 255 - a;
                dp[0] = static_cast<uint8_t>((sp[0] * inv + gp[0] * a) / 255);
                dp[1] = static_cast<uint8_t>((sp[1] * inv + gp[1] * a) / 255);
                dp[2] = static_cast<uint8_t>((sp[2] * inv + gp[2] * a) / 255);
            }
        }
    }

    // 7. Overwrite original file safely at full original resolution (Q98 4:4:4; no duplicate kept)
    res.outPath = origPath;
    std::string tmpPath = origPath + ".photoup_tmp";
    auto slash = res.outPath.rfind('/');
    res.shortName = (slash == std::string::npos) ? res.outPath : res.outPath.substr(slash + 1);
    res.outW = full.w;
    res.outH = full.h;
    if (saveJpegRGB24(tmpPath, outRgb.data(), full.w, full.h, 98)) {
        std::remove(origPath.c_str());
        res.ok = (std::rename(tmpPath.c_str(), origPath.c_str()) == 0);
        if (!res.ok) std::remove(tmpPath.c_str());
    } else {
        std::remove(tmpPath.c_str());
        res.ok = false;
    }
    if (!res.ok) res.errorMsg = "Failed to save edited photo";
    return res;
}

class AsyncGeminiEraser {
public:
    AsyncGeminiEraser() {
        worker = std::thread([this]() { run(); });
    }
    ~AsyncGeminiEraser() {
        {
            std::lock_guard<std::mutex> lk(mtx);
            stop = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }
    bool start(const std::string& apiKey, const std::string& path, const std::vector<EraseDot>& strokes) {
        std::lock_guard<std::mutex> lk(mtx);
        if (busy) return false;
        jobKey = apiKey;
        jobPath = path;
        jobStrokes = strokes;
        hasJob = true;
        busy = true;
        cv.notify_one();
        return true;
    }
    bool isBusy() {
        std::lock_guard<std::mutex> lk(mtx);
        return busy;
    }
    bool pollResult(GeminiEraseResult& out) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!hasRes) return false;
        out = std::move(lastRes);
        hasRes = false;
        return true;
    }
private:
    void run() {
        while (true) {
            std::string k, p;
            std::vector<EraseDot> st;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [this]() { return stop || hasJob; });
                if (stop) break;
                k = jobKey;
                p = jobPath;
                st = std::move(jobStrokes);
                hasJob = false;
            }
            GeminiEraseResult r = runGeminiEraseJob(k, p, st);
            {
                std::lock_guard<std::mutex> lk(mtx);
                lastRes = std::move(r);
                hasRes = true;
                busy = false;
            }
        }
    }
    std::mutex mtx;
    std::condition_variable cv;
    std::thread worker;
    bool stop = false;
    bool hasJob = false;
    bool busy = false;
    bool hasRes = false;
    std::string jobKey;
    std::string jobPath;
    std::vector<EraseDot> jobStrokes;
    GeminiEraseResult lastRes;
};

class AsyncSaver {
public:
    AsyncSaver() {
        worker_ = std::thread([this]() { loop(); });
    }
    ~AsyncSaver() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void enqueue(const std::string& path, const EditState& ed) {
        std::lock_guard<std::mutex> lk(mtx_);
        jobs_.push_back({path, ed});
        cv_.notify_one();
    }

    bool isSaving() {
        std::lock_guard<std::mutex> lk(mtx_);
        return active_ || !jobs_.empty();
    }

    bool pollDone(SaveResult& out) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (done_.empty()) return false;
        out = std::move(done_.front());
        done_.pop_front();
        return true;
    }

private:
    struct SaveJob { std::string path; EditState ed; };

    void loop() {
        while (true) {
            SaveJob job;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [this]() { return stop_ || !jobs_.empty(); });
                if (stop_ && jobs_.empty()) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
                active_ = true;
            }
            SaveResult r = runFullResSave(job.path, job.ed);
            {
                std::lock_guard<std::mutex> lk(mtx_);
                active_ = false;
                done_.push_back(std::move(r));
            }
        }
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<SaveJob> jobs_;
    std::deque<SaveResult> done_;
    bool active_ = false;
    bool stop_ = false;
    std::thread worker_;
};

class TextureLRUCache {
public:
    explicit TextureLRUCache(int maxItems, bool keepCpuPixels = false)
        : maxItems_(maxItems), keepCpuPixels_(keepCpuPixels) {}

    void clear() {
        for (auto& kv : map_) {
            if (kv.second.tex) SDL_DestroyTexture(kv.second.tex);
        }
        map_.clear();
    }

    void remove(const std::string& path) {
        auto it = map_.find(path);
        if (it != map_.end()) {
            if (it->second.tex) SDL_DestroyTexture(it->second.tex);
            map_.erase(it);
        }
    }

    bool has(const std::string& path) const {
        return map_.find(path) != map_.end();
    }

    TexEntry* get(const std::string& path, Uint32 now) {
        auto it = map_.find(path);
        if (it == map_.end()) return nullptr;
        it->second.lastUsed = now;
        return &it->second;
    }

    void insert(SDL_Renderer* renderer, const DecodedImage& img, Uint32 now) {
        remove(img.path);
        evictIfNeeded();

        TexEntry te{};
        te.lastUsed = now;
        te.w = img.w;
        te.h = img.h;
        te.origW = img.origW;
        te.origH = img.origH;
        te.channels = img.channels;

        if (img.ok && !img.pixels.empty() && img.w > 0 && img.h > 0) {
            Uint32 fmt = (img.channels == 3) ? SDL_PIXELFORMAT_RGB24 : SDL_PIXELFORMAT_RGBA32;
            SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
                const_cast<uint8_t*>(img.pixels.data()),
                img.w, img.h, img.channels * 8, img.w * img.channels, fmt
            );
            if (surf) {
                te.tex = SDL_CreateTextureFromSurface(renderer, surf);
                SDL_FreeSurface(surf);
            }
            if (keepCpuPixels_) {
                te.cpuPixels = img.pixels;
            }
        }
        map_[img.path] = std::move(te);
    }

private:
    void evictIfNeeded() {
        while (static_cast<int>(map_.size()) >= maxItems_) {
            auto oldest = map_.begin();
            for (auto it = map_.begin(); it != map_.end(); ++it) {
                if (it->second.lastUsed < oldest->second.lastUsed) oldest = it;
            }
            if (oldest->second.tex) SDL_DestroyTexture(oldest->second.tex);
            map_.erase(oldest);
        }
    }

    int maxItems_;
    bool keepCpuPixels_;
    std::unordered_map<std::string, TexEntry> map_;
};

static SDL_Rect computeFitRect(int w, int h, const SDL_Rect& viewport) {
    if (w <= 0 || h <= 0) return viewport;
    float sc = std::min(static_cast<float>(viewport.w) / w,
                        static_cast<float>(viewport.h) / h);
    int dw = std::max(1, static_cast<int>(std::round(w * sc)));
    int dh = std::max(1, static_cast<int>(std::round(h * sc)));
    return {
        viewport.x + (viewport.w - dw) / 2,
        viewport.y + (viewport.h - dh) / 2,
        dw, dh
    };
}

static bool hitRect(int x, int y, const SDL_Rect& r) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void drawCircleOutline(SDL_Renderer* r, int cx, int cy, int rad, SDL_Color col) {
    SDL_SetRenderDrawColor(r, col.r, col.g, col.b, col.a);
    constexpr int SEGS = 48;
    for (int i = 0; i < SEGS; ++i) {
        float a1 = (2.0f * 3.14159265f * i) / SEGS;
        float a2 = (2.0f * 3.14159265f * (i + 1)) / SEGS;
        int x1 = cx + static_cast<int>(std::round(std::cos(a1) * rad));
        int y1 = cy + static_cast<int>(std::round(std::sin(a1) * rad));
        int x2 = cx + static_cast<int>(std::round(std::cos(a2) * rad));
        int y2 = cy + static_cast<int>(std::round(std::sin(a2) * rad));
        SDL_RenderDrawLine(r, x1, y1, x2, y2);
    }
}

int main(int, char**) {
    socketInitializeDefault();
    g_usbReady = initUsbOtgRobust();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();

    if (SDL_Init(SDL_INIT_VIDEO) != 0) return 1;
    IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG | IMG_INIT_WEBP);

    SDL_Window* window = SDL_CreateWindow(
        "Photo Up",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        SCREEN_W, SCREEN_H,
        SDL_WINDOW_FULLSCREEN
    );
    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC
    );
    SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    const SDL_Rect sidebarRect = {
        0, HEADER_H, SIDEBAR_W, SCREEN_H - HEADER_H - FOOTER_H
    };
    const SDL_Rect toolbarRect = {
        SIDEBAR_W + 1, HEADER_H, SCREEN_W - SIDEBAR_W - 1, TOOLBAR_H
    };
    const SDL_Rect mainViewport = {
        SIDEBAR_W + 16,
        HEADER_H + TOOLBAR_H + 8,
        SCREEN_W - SIDEBAR_W - 32,
        SCREEN_H - HEADER_H - TOOLBAR_H - FOOTER_H - 16
    };

    // Touch Edit & Cloud Toolbar buttons (cleanly arranged across 1044px width)
    const int btnY = HEADER_H + 5;
    const int btnH = 32;
    const SDL_Rect btnAuto     = {SIDEBAR_W + 8,   btnY,  72, btnH};
    const SDL_Rect btnWB       = {SIDEBAR_W + 86,  btnY,  54, btnH};
    const SDL_Rect btnSpot     = {SIDEBAR_W + 146, btnY,  72, btnH};
    const SDL_Rect btnSpotSub  = {SIDEBAR_W + 224, btnY,  32, btnH};
    const SDL_Rect btnSpotAdd  = {SIDEBAR_W + 260, btnY,  32, btnH};
    const SDL_Rect btnCrop     = {SIDEBAR_W + 298, btnY,  72, btnH};
    const SDL_Rect btnErase    = {SIDEBAR_W + 376, btnY,  86, btnH};
    const SDL_Rect btnReset    = {SIDEBAR_W + 468, btnY,  58, btnH};
    const SDL_Rect btnSave     = {SCREEN_W - 274,  btnY,  78, btnH};
    const SDL_Rect btnUpload   = {SCREEN_W - 190,  btnY, 108, btnH};
    const SDL_Rect btnSettings = {SCREEN_W - 76,   btnY,  68, btnH};

    AppMode mode = AppMode::FOLDER_PICKER;
    std::string currentDir = "STORAGE://";
    std::vector<FileEntry> allEntries;
    std::vector<FileEntry> imageEntries;
    scanDirectory(currentDir, allEntries, imageEntries);

    int pickerIdx = 0;
    int pickerScroll = 0;

    int imgIdx = 0;
    float thumbScrollPx = 0.0f;
    float sidebarVelocity = 0.0f;
    bool  sidebarTouching = false;
    int   sidebarLastY = 0;
    float sidebarDragDist = 0.0f;

    AsyncImageLoader loader;
    AsyncSaver saver;
    AsyncGeminiEraser geminiEraser;
    std::vector<EraseDot> eraseStrokes;
    float eraseBrushR = 0.045f;
    bool paintingErase = false;
    int toolbarIdx = 0;      // 0..10: AUTO, WB, SPOT, -, +, CROP, ERASE, RST, SAVE, UPLOAD, SET
    bool toolbarFocus = false;
    float lastEraseX = -1.0f, lastEraseY = -1.0f;
    AsyncUploader uploader;
    AppSettings settings = loadSettings();
    bool showSettingsModal = false;
    TextureLRUCache thumbCache(MAX_THUMB_CACHE, false);
    TextureLRUCache previewCache(MAX_PREVIEW_CACHE, true);

    bool cpuBoosted = false;
    auto updateCpuBoost = [&](bool wantBoost) {
        if (wantBoost != cpuBoosted) {
            appletSetCpuBoostMode(wantBoost ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
            cpuBoosted = wantBoost;
        }
    };

    SDL_Texture* fullTex = nullptr;
    std::string fullTexPath;
    int fullW = 0, fullH = 0;
    bool zoom1to1 = false;
    bool loadingFull = false;
    float panX = 0.0f, panY = 0.0f;
    float pendingFocusNormX = 0.5f, pendingFocusNormY = 0.5f;

    // Live Edit state + edited preview texture
    EditTool activeTool = EditTool::NONE;
    EditState edit;
    SDL_Texture* editedPreviewTex = nullptr;
    int editedPreviewW = 0, editedPreviewH = 0;
    bool editedPreviewDirty = false;
    std::vector<uint8_t> editedBuf;

    auto clearEditedPreview = [&]() {
        if (editedPreviewTex) { SDL_DestroyTexture(editedPreviewTex); editedPreviewTex = nullptr; }
        editedPreviewW = editedPreviewH = 0;
        editedPreviewDirty = false;
    };

    auto clearFullTex = [&]() {
        if (fullTex) { SDL_DestroyTexture(fullTex); fullTex = nullptr; }
        fullTexPath.clear();
        fullW = fullH = 0;
        loadingFull = false;
    };

    auto clampPan = [&]() {
        float maxX = std::max(0.0f, static_cast<float>(fullW - mainViewport.w));
        float maxY = std::max(0.0f, static_cast<float>(fullH - mainViewport.h));
        panX = std::clamp(panX, 0.0f, maxX);
        panY = std::clamp(panY, 0.0f, maxY);
    };

    auto maxThumbScrollPx = [&]() -> float {
        float totalH = SIDEBAR_PAD_TOP + static_cast<float>(imageEntries.size()) * THUMB_SLOT + 8.0f;
        return std::max(0.0f, totalH - static_cast<float>(sidebarRect.h));
    };

    auto ensureSelectedThumbVisible = [&]() {
        if (imageEntries.empty()) { thumbScrollPx = 0.0f; return; }
        float itemTop = SIDEBAR_PAD_TOP + static_cast<float>(imgIdx) * THUMB_SLOT;
        float itemBot = itemTop + THUMB_H + 8.0f;
        if (itemTop < thumbScrollPx + 6.0f) {
            thumbScrollPx = std::max(0.0f, itemTop - SIDEBAR_PAD_TOP);
        } else if (itemBot > thumbScrollPx + sidebarRect.h) {
            thumbScrollPx = itemBot - sidebarRect.h;
        }
        thumbScrollPx = std::clamp(thumbScrollPx, 0.0f, maxThumbScrollPx());
    };

    std::string toastMsg;
    Uint32 toastUntil = 0;
    bool toastError = false;
    auto showToast = [&](const std::string& msg, bool err = false, Uint32 ms = 2000) {
        toastMsg = msg;
        toastError = err;
        toastUntil = SDL_GetTicks() + ms;
    };

    ensureTrashDir();
    std::vector<TrashRecord> undoStack;
    uint64_t trashSeq = 1;

    auto scheduleVisibleThumbs = [&]() {
        if (imageEntries.empty()) return;
        int n = static_cast<int>(imageEntries.size());
        int firstVis = std::max(0, static_cast<int>(thumbScrollPx / THUMB_SLOT) - 2);
        int lastVis  = std::min(n - 1, firstVis + 10);
        for (int i = firstVis; i <= lastVis; ++i) {
            if (!thumbCache.has(imageEntries[i].fullPath)) {
                loader.request(imageEntries[i].fullPath, LoadKind::THUMB, 50 - (i - firstVis));
            }
        }
    };

    auto scheduleAllThumbnailsBackground = [&]() {
        int limit = std::min(static_cast<int>(imageEntries.size()), 150);
        for (int i = 0; i < limit; ++i) {
            if (!thumbCache.has(imageEntries[i].fullPath)) {
                loader.request(imageEntries[i].fullPath, LoadKind::THUMB, 10);
            }
        }
    };

    auto schedulePrefetch = [&]() {
        if (imageEntries.empty()) return;
        int n = static_cast<int>(imageEntries.size());
        const std::string& curPath = imageEntries[imgIdx].fullPath;

        if (!previewCache.has(curPath)) {
            loader.request(curPath, LoadKind::PREVIEW, 100);
        }
        const int offsets[] = {1, -1, 2, 3, -2, 4};
        int prio = 85;
        for (int off : offsets) {
            int idx = imgIdx + off;
            if (idx >= 0 && idx < n) {
                const std::string& p = imageEntries[idx].fullPath;
                if (!previewCache.has(p)) {
                    loader.request(p, LoadKind::PREVIEW, prio);
                }
            }
            prio -= 4;
        }
        scheduleVisibleThumbs();
    };

    auto triggerAutoSaveIfDirty = [&]() {
        if (edit.dirty && edit.hasEdits() && !imageEntries.empty()) {
            saver.enqueue(imageEntries[imgIdx].fullPath, edit);
            edit.dirty = false;
            showToast("Auto-saving full resolution...", false, 2000);
        }
    };

    auto selectPhoto = [&](int idx, bool scrollSidebar = true) {
        triggerAutoSaveIfDirty();
        edit.reset();
        eraseStrokes.clear();
        activeTool = EditTool::NONE;
        clearEditedPreview();

        if (imageEntries.empty()) {
            clearFullTex();
            zoom1to1 = false;
            return;
        }
        imgIdx = std::clamp(idx, 0, static_cast<int>(imageEntries.size()) - 1);
        zoom1to1 = false;
        clearFullTex();
        if (scrollSidebar) {
            sidebarVelocity = 0.0f;
            ensureSelectedThumbVisible();
        }
        schedulePrefetch();
    };

    auto rebuildEditedPreviewIfNeeded = [&](Uint32 now) {
        if (!editedPreviewDirty || imageEntries.empty()) return;
        TexEntry* pv = previewCache.get(imageEntries[imgIdx].fullPath, now);
        if (!pv || pv->cpuPixels.empty()) return;

        editedPreviewDirty = false;
        bool hasWB = (edit.wbMode != 0 || std::abs(edit.wbTemp) > 0.5f || std::abs(edit.wbTint) > 0.5f);
        if (!edit.autoLight && !hasWB && !(edit.spotEnabled && std::abs(edit.spotEV) > 0.02f) && edit.noiseLevel <= 0) {
            clearEditedPreview();
            return;
        }

        if (edit.autoLight) {
            computeAutoLightParams(pv->cpuPixels.data(), pv->w, pv->h, pv->channels, edit);
        }
        if (hasWB) {
            computeWhiteBalanceGains(pv->cpuPixels.data(), pv->w, pv->h, pv->channels, edit);
        }

        editedBuf.resize(pv->cpuPixels.size());
        applyLightEdits(pv->cpuPixels.data(), editedBuf.data(), pv->w, pv->h, pv->channels, edit);
        if (edit.noiseLevel > 0) {
            applyNoiseReduction(editedBuf.data(), pv->w, pv->h, pv->channels, edit.noiseLevel);
        }

        Uint32 fmt = (pv->channels == 3) ? SDL_PIXELFORMAT_RGB24 : SDL_PIXELFORMAT_RGBA32;
        SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
            editedBuf.data(), pv->w, pv->h, pv->channels * 8, pv->w * pv->channels, fmt
        );
        if (surf) {
            if (editedPreviewTex) SDL_DestroyTexture(editedPreviewTex);
            editedPreviewTex = SDL_CreateTextureFromSurface(renderer, surf);
            editedPreviewW = pv->w;
            editedPreviewH = pv->h;
            SDL_FreeSurface(surf);
        }
    };

    auto performSoftDelete = [&]() {
        if (imageEntries.empty()) return;
        edit.reset();
        eraseStrokes.clear();
        activeTool = EditTool::NONE;
        clearEditedPreview();

        std::string delPath = imageEntries[imgIdx].fullPath;
        std::string delName = imageEntries[imgIdx].name;

        std::string tdir = getTrashDirForPath(delPath);
        char tbuf[256];
        std::snprintf(tbuf, sizeof(tbuf), "%s/%llu_%s",
                      tdir.c_str(), static_cast<unsigned long long>(trashSeq++), delName.c_str());
        std::string trashPath = tbuf;

        bool ok = false;
        if (std::rename(delPath.c_str(), trashPath.c_str()) == 0) {
            undoStack.push_back({delPath, trashPath, delName, currentDir});
            ok = true;
        } else if (std::remove(delPath.c_str()) == 0) {
            ok = true;
        }

        if (ok) {
            thumbCache.remove(delPath);
            previewCache.remove(delPath);
            clearFullTex();
            scanDirectory(currentDir, allEntries, imageEntries);
            showToast("Deleted: " + delName + "  (ZL+X = Undo)");
            if (imageEntries.empty()) {
                zoom1to1 = false;
                mode = AppMode::FOLDER_PICKER;
            } else {
                thumbScrollPx = std::clamp(thumbScrollPx, 0.0f, maxThumbScrollPx());
                selectPhoto(std::min(imgIdx, static_cast<int>(imageEntries.size()) - 1), true);
            }
        } else {
            showToast("Delete failed!", true);
        }
    };

    auto performUndoDelete = [&]() {
        if (undoStack.empty()) {
            showToast("Nothing to undo", true, 1400);
            return;
        }
        TrashRecord rec = undoStack.back();
        undoStack.pop_back();

        if (std::rename(rec.trashPath.c_str(), rec.origPath.c_str()) == 0) {
            if (currentDir != rec.dirPath) {
                currentDir = rec.dirPath;
                loader.cancelAll();
                thumbCache.clear();
                previewCache.clear();
                clearFullTex();
            }
            scanDirectory(currentDir, allEntries, imageEntries);
            int restoredIdx = 0;
            for (int i = 0; i < static_cast<int>(imageEntries.size()); ++i) {
                if (imageEntries[i].fullPath == rec.origPath) {
                    restoredIdx = i;
                    break;
                }
            }
            mode = AppMode::GALLERY;
            selectPhoto(restoredIdx, true);
            scheduleAllThumbnailsBackground();
            showToast("Restored: " + rec.name, false, 2200);
        } else {
            showToast("Restore failed!", true, 2200);
        }
    };

    auto toggleZoomAt = [&](int sx, int sy) {
        if (imageEntries.empty() || activeTool != EditTool::NONE) return;
        if (zoom1to1) {
            zoom1to1 = false;
            return;
        }
        const std::string& curPath = imageEntries[imgIdx].fullPath;
        TexEntry* pv = previewCache.get(curPath, SDL_GetTicks());
        SDL_Rect fr = pv ? computeFitRect(pv->w, pv->h, mainViewport) : mainViewport;
        pendingFocusNormX = 0.5f;
        pendingFocusNormY = 0.5f;
        if (fr.w > 0 && fr.h > 0 &&
            sx >= fr.x && sx <= fr.x + fr.w &&
            sy >= fr.y && sy <= fr.y + fr.h) {
            pendingFocusNormX = static_cast<float>(sx - fr.x) / fr.w;
            pendingFocusNormY = static_cast<float>(sy - fr.y) / fr.h;
        }
        zoom1to1 = true;
        if (fullTex && fullTexPath == curPath) {
            panX = pendingFocusNormX * fullW - mainViewport.w * 0.5f;
            panY = pendingFocusNormY * fullH - mainViewport.h * 0.5f;
            clampPan();
        } else {
            loadingFull = true;
            loader.request(curPath, LoadKind::FULL_1TO1, 130);
        }
    };

    Uint32 lastNavTick = 0;
    Uint32 lastUsbCheckTick = 0;
    size_t lastUsbCount = listMountedUsbDrives(g_usbReady).size();
    bool prevTouchDown = false;
    int prevTx = 0, prevTy = 0;
    bool draggingMain = false;
    bool draggingSpot = false;
    bool draggingCrop = false;

    Uint32 lastMainTapTick = 0;
    int lastMainTapX = 0, lastMainTapY = 0;

    while (appletMainLoop()) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) goto cleanup;
        }

        Uint32 now = SDL_GetTicks();

        // Poll completed background saves
        // Hot-plug monitor for USB OTG drives (checks every 500ms)
        if (g_usbReady && now - lastUsbCheckTick > 350) {
            lastUsbCheckTick = now;
            auto usbs = listMountedUsbDrives(g_usbReady);
            if (usbs.size() > lastUsbCount) {
                showToast("USB OTG Connected: " + usbs.back().rootPath + "  ([X] in Dir to switch)", false, 3000);
                if (mode == AppMode::FOLDER_PICKER && currentDir == "STORAGE://") {
                    scanDirectory(currentDir, allEntries, imageEntries);
                }
            } else if (usbs.size() < lastUsbCount) {
                showToast("USB OTG Disconnected", true, 2600);
                if (currentDir != "STORAGE://" && getDrivePrefix(currentDir) != "sdmc:/") {
                    bool stillMounted = false;
                    std::string curDrv = getDrivePrefix(currentDir);
                    for (const auto& u : usbs) {
                        if (u.rootPath == curDrv) { stillMounted = true; break; }
                    }
                    if (!stillMounted) {
                        loader.cancelAll();
                        thumbCache.clear();
                        previewCache.clear();
                        clearFullTex();
                        zoom1to1 = false;
                        activeTool = EditTool::NONE;
                        mode = AppMode::FOLDER_PICKER;
                        currentDir = "STORAGE://";
                        scanDirectory(currentDir, allEntries, imageEntries);
                        pickerIdx = 0;
                        pickerScroll = 0;
                    }
                } else if (mode == AppMode::FOLDER_PICKER && currentDir == "STORAGE://") {
                    scanDirectory(currentDir, allEntries, imageEntries);
                }
            }
            lastUsbCount = usbs.size();
        }

        SaveResult sr;
        if (saver.pollDone(sr)) {
            if (sr.ok) {
                char msg[160];
                std::snprintf(msg, sizeof(msg), "Saved (Q98): %s (%dx%d)", sr.shortName.c_str(), sr.outW, sr.outH);
                showToast(msg, false, 2600);
                thumbCache.remove(sr.outPath);
                previewCache.remove(sr.outPath);
                if (!imageEntries.empty() && imageEntries[imgIdx].fullPath == sr.outPath) {
                    edit.reset();
                    clearEditedPreview();
                    clearFullTex();
                }
                std::string keepPath = (!imageEntries.empty()) ? imageEntries[imgIdx].fullPath : "";
                scanDirectory(currentDir, allEntries, imageEntries);
                for (int i = 0; i < static_cast<int>(imageEntries.size()); ++i) {
                    if (imageEntries[i].fullPath == keepPath) { imgIdx = i; break; }
                }
                scheduleVisibleThumbs();
                schedulePrefetch();
            } else {
                showToast("Auto-save failed!", true, 2500);
            }
        }

        bool upJustDone = false;
        UploadStatus upStat = uploader.snapshot(upJustDone);
        if (upJustDone) {
            char umsg[160];
            if (upStat.failCount == 0) {
                std::snprintf(umsg, sizeof(umsg), "Uploaded %d/%d photos to Google Drive!", upStat.okCount, upStat.totalCount);
                showToast(umsg, false, 3500);
            } else {
                if (!upStat.lastError.empty()) {
                    std::snprintf(umsg, sizeof(umsg), "Upload fail (%d/%d): %s", upStat.okCount, upStat.totalCount, upStat.lastError.c_str());
                } else {
                    std::snprintf(umsg, sizeof(umsg), "Upload done: %d OK, %d failed (check Wi-Fi/URL)", upStat.okCount, upStat.failCount);
                }
                showToast(umsg, true, 4500);
            }
        }

        GeminiEraseResult gres;
        if (geminiEraser.pollResult(gres)) {
            if (gres.ok) {
                char gmsg[160];
                std::snprintf(gmsg, sizeof(gmsg), "AI Removed -> %s (%dx%d)", gres.shortName.c_str(), gres.outW, gres.outH);
                showToast(gmsg, false, 3500);
                eraseStrokes.clear();
                activeTool = EditTool::NONE;
                // Invalidate caches & reload the overwritten cleaned photo immediately!
                std::string newPath = gres.outPath;
                thumbCache.remove(newPath);
                previewCache.remove(newPath);
                scanDirectory(currentDir, allEntries, imageEntries);
                for (int i = 0; i < static_cast<int>(imageEntries.size()); ++i) {
                    if (imageEntries[i].fullPath == newPath) {
                        imgIdx = i;
                        edit.reset();
                        clearEditedPreview();
                        clearFullTex();
                        zoom1to1 = false;
                        break;
                    }
                }
                scheduleVisibleThumbs();
                schedulePrefetch();
            } else {
                showToast(gres.errorMsg.empty() ? "Gemini AI erase failed!" : gres.errorMsg, true, 3500);
            }
        }

        // Drain up to 6 completed background decodes per frame
        for (int k = 0; k < 6; ++k) {
            DecodedImage done;
            if (!loader.pollCompleted(done)) break;

            if (done.kind == LoadKind::THUMB) {
                thumbCache.insert(renderer, done, now);
            } else if (done.kind == LoadKind::PREVIEW) {
                previewCache.insert(renderer, done, now);
                if (!imageEntries.empty() && done.path == imageEntries[imgIdx].fullPath && edit.hasEdits()) {
                    editedPreviewDirty = true;
                }
            } else if (done.kind == LoadKind::FULL_1TO1) {
                if (!imageEntries.empty() && done.path == imageEntries[imgIdx].fullPath) {
                    clearFullTex();
                    if (done.ok && !done.pixels.empty()) {
                        Uint32 fmt = (done.channels == 3) ? SDL_PIXELFORMAT_RGB24 : SDL_PIXELFORMAT_RGBA32;
                        SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(
                            done.pixels.data(), done.w, done.h, done.channels * 8, done.w * done.channels, fmt
                        );
                        if (surf) {
                            fullTex = SDL_CreateTextureFromSurface(renderer, surf);
                            SDL_FreeSurface(surf);
                        }
                        if (fullTex) {
                            fullTexPath = done.path;
                            fullW = done.w;
                            fullH = done.h;
                            panX = pendingFocusNormX * fullW - mainViewport.w * 0.5f;
                            panY = pendingFocusNormY * fullH - mainViewport.h * 0.5f;
                            clampPan();
                        } else {
                            zoom1to1 = false;
                            showToast("1:1 texture too large (use Full RAM mode)", true, 2500);
                        }
                    } else {
                        zoom1to1 = false;
                        showToast("Failed to load 1:1 image", true, 2500);
                    }
                    loadingFull = false;
                }
            }
        }

        rebuildEditedPreviewIfNeeded(now);

        updateCpuBoost(mode == AppMode::GALLERY && (loader.isBusy() || saver.isSaving()));

        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);
        u64 kHeld = padGetButtons(&pad);
        HidAnalogStickState lstick = padGetStickPos(&pad, 0);
        HidAnalogStickState rstick = padGetStickPos(&pad, 1);

        HidTouchScreenState touchState{};
        hidGetTouchScreenStates(&touchState, 1);
        bool touchDown = (touchState.count > 0);
        int tx = touchDown ? static_cast<int>(touchState.touches[0].x) : 0;
        int ty = touchDown ? static_cast<int>(touchState.touches[0].y) : 0;

        if (kDown & HidNpadButton_Plus) {
            triggerAutoSaveIfDirty();
            break;
        }

        // Global ZL + X Undo & instant X Delete
        bool zlHeld = (kHeld & HidNpadButton_ZL) != 0;
        bool zrHeld = (kHeld & HidNpadButton_ZR) != 0;
        if (zlHeld && (kDown & HidNpadButton_X)) {
            performUndoDelete();
        } else if (!zlHeld && !zrHeld && !showSettingsModal && (kDown & HidNpadButton_X) && mode == AppMode::GALLERY) {
            performSoftDelete();
        }

        if (showSettingsModal) {
            const SDL_Rect btnEditUrl  = {190, 496, 290, 48};
            const SDL_Rect btnEditKey  = {500, 496, 330, 48};
            const SDL_Rect btnCloseSet = {850, 496, 230, 48};
            bool editUrlPressed = (kDown & HidNpadButton_A) != 0;
            bool editKeyPressed = (kDown & HidNpadButton_X) != 0;
            bool closePressed   = (kDown & HidNpadButton_B) != 0;
            if (touchDown && !prevTouchDown) {
                if (hitRect(tx, ty, btnEditUrl)) editUrlPressed = true;
                else if (hitRect(tx, ty, btnEditKey)) editKeyPressed = true;
                else if (hitRect(tx, ty, btnCloseSet)) closePressed = true;
            }
            if (editUrlPressed) {
                if (editTextWithKeyboard(settings.gdriveUrl,
                                         "Google Drive Upload URL (Apps Script Web App)",
                                         "https://script.google.com/macros/s/.../exec")) {
                    saveSettings(settings);
                    showToast("Google Drive URL saved!", false, 2000);
                }
            } else if (editKeyPressed) {
                if (editTextWithKeyboard(settings.geminiApiKey,
                                         "Gemini API Key (AI Studio)",
                                         "AIza...")) {
                    saveSettings(settings);
                    showToast("Gemini API Key saved!", false, 2000);
                }
            } else if (closePressed) {
                showSettingsModal = false;
            }
        } else if (mode == AppMode::FOLDER_PICKER) {
            int move = 0;
            if (kDown & HidNpadButton_AnyUp) move = -1;
            else if (kDown & HidNpadButton_AnyDown) move = 1;
            else if (kDown & HidNpadButton_L) move = -10;
            else if (kDown & HidNpadButton_R) move = 10;
            else if ((kHeld & HidNpadButton_AnyUp) && now - lastNavTick > 95) move = -1;
            else if ((kHeld & HidNpadButton_AnyDown) && now - lastNavTick > 95) move = 1;

            if (move != 0 && !allEntries.empty()) {
                pickerIdx = std::clamp(pickerIdx + move, 0, static_cast<int>(allEntries.size()) - 1);
                if (pickerIdx < pickerScroll) pickerScroll = pickerIdx;
                if (pickerIdx >= pickerScroll + BROWSER_VISIBLE_ROWS) {
                    pickerScroll = pickerIdx - BROWSER_VISIBLE_ROWS + 1;
                }
                lastNavTick = now;
            }

            const SDL_Rect btnStorageHdr = {SCREEN_W - 220, 8, 200, 32};
            if (touchDown && !prevTouchDown && hitRect(tx, ty, btnStorageHdr)) {
                currentDir = "STORAGE://";
                loader.cancelAll();
                thumbCache.clear();
                previewCache.clear();
                clearFullTex();
                scanDirectory(currentDir, allEntries, imageEntries);
                pickerIdx = 0;
                pickerScroll = 0;
            } else if (touchDown && !prevTouchDown && ty >= HEADER_H + 8 && ty < SCREEN_H - FOOTER_H) {
                int row = (ty - (HEADER_H + 8)) / BROWSER_ROW_H;
                int idx = pickerScroll + row;
                if (idx >= 0 && idx < static_cast<int>(allEntries.size())) {
                    if (idx == pickerIdx) kDown |= HidNpadButton_A;
                    else pickerIdx = idx;
                }
            }

            if ((kDown & HidNpadButton_A) && !allEntries.empty()) {
                const auto& item = allEntries[pickerIdx];
                if (item.isDir) {
                    currentDir = item.fullPath;
                    if (currentDir != "STORAGE://" && !currentDir.empty() && currentDir.back() != '/') currentDir += '/';
                    loader.cancelAll();
                    thumbCache.clear();
                    previewCache.clear();
                    clearFullTex();
                    scanDirectory(currentDir, allEntries, imageEntries);
                    pickerIdx = 0;
                    pickerScroll = 0;
                } else {
                    int target = 0;
                    for (int i = 0; i < static_cast<int>(imageEntries.size()); ++i) {
                        if (imageEntries[i].fullPath == item.fullPath) { target = i; break; }
                    }
                    mode = AppMode::GALLERY;
                    selectPhoto(target, true);
                    scheduleAllThumbnailsBackground();
                }
            } else if ((kDown & HidNpadButton_X) && !zlHeld && !zrHeld) {
                currentDir = "STORAGE://";
                loader.cancelAll();
                thumbCache.clear();
                previewCache.clear();
                clearFullTex();
                scanDirectory(currentDir, allEntries, imageEntries);
                pickerIdx = 0;
                pickerScroll = 0;
            } else if (kDown & HidNpadButton_B) {
                if (currentDir != "STORAGE://") {
                    currentDir = parentPath(currentDir);
                    loader.cancelAll();
                    thumbCache.clear();
                    previewCache.clear();
                    clearFullTex();
                    scanDirectory(currentDir, allEntries, imageEntries);
                    pickerIdx = 0;
                    pickerScroll = 0;
                } else if (!imageEntries.empty()) {
                    mode = AppMode::GALLERY;
                    selectPhoto(imgIdx, true);
                    scheduleAllThumbnailsBackground();
                }
            } else if (kDown & HidNpadButton_Minus) {
                if (g_usbReady) usbHsFsExit();
                g_usbReady = initUsbOtgRobust();
                lastUsbCount = listMountedUsbDrives(g_usbReady).size();
                currentDir = "STORAGE://";
                scanDirectory(currentDir, allEntries, imageEntries);
                pickerIdx = 0;
                pickerScroll = 0;
                char umsg[128];
                if (g_usbReady) {
                    std::snprintf(umsg, sizeof(umsg), "USB Rescan: %zu drive(s) mounted", lastUsbCount);
                    showToast(umsg, false, 2000);
                } else {
                    std::snprintf(umsg, sizeof(umsg), "USB Init failed (0x%X) - try Hold R (Full RAM)", static_cast<unsigned>(g_usbInitRc));
                    showToast(umsg, true, 3000);
                }
            } else if ((kDown & HidNpadButton_Y) && !imageEntries.empty()) {
                mode = AppMode::GALLERY;
                selectPhoto(0, true);
                scheduleAllThumbnailsBackground();
            }
        } else {
            // ==================== GALLERY + QUICK EDIT MODE ====================
            auto toggleAutoLight = [&]() {
                zoom1to1 = false;
                edit.autoLight = !edit.autoLight;
                edit.dirty = edit.hasEdits();
                editedPreviewDirty = true;
                showToast(edit.autoLight ? "Auto-Light: ON" : "Auto-Light: OFF", false, 1200);
            };
            auto toggleSpotTool = [&]() {
                zoom1to1 = false;
                if (activeTool == EditTool::SPOT) {
                    activeTool = EditTool::NONE;
                } else {
                    activeTool = EditTool::SPOT;
                    edit.spotEnabled = true;
                    edit.dirty = true;
                    editedPreviewDirty = true;
                    showToast("Spot Light: Touch/Stick to move, R-Stick/[-/+] EV", false, 1800);
                }
            };
            auto toggleCropTool = [&]() {
                zoom1to1 = false;
                if (activeTool == EditTool::CROP) {
                    activeTool = EditTool::NONE;
                } else {
                    activeTool = EditTool::CROP;
                    if (!edit.cropEnabled) {
                        edit.cropEnabled = true;
                        edit.cropScale = 0.85f;
                        edit.cropX = 0.075f;
                        edit.cropY = 0.075f;
                    }
                    edit.dirty = true;
                    showToast("Crop (Same Ratio): Stick/Drag move, R-Stick zoom", false, 1800);
                }
            };
            auto resetEdits = [&]() {
                edit.reset();
        eraseStrokes.clear();
                activeTool = EditTool::NONE;
                clearEditedPreview();
                showToast("Edits reset", false, 1200);
            };
            auto manualSaveNow = [&]() {
                if (!edit.hasEdits()) {
                    showToast("No edits to save", true, 1400);
                    return;
                }
                edit.dirty = true;
                triggerAutoSaveIfDirty();
            };



            auto activateToolbarIdx = [&](int idx) {
                switch (idx) {
                    case 0: toggleAutoLight(); break;
                    case 1:
                        if (activeTool == EditTool::WB) activeTool = EditTool::NONE;
                        else {
                            zoom1to1 = false;
                            activeTool = EditTool::WB;
                            if (edit.wbMode == 0 && std::abs(edit.wbTemp) < 0.5f) {
                                edit.wbMode = 1;
                                edit.dirty = true;
                                editedPreviewDirty = true;
                            }
                            showToast("White Balance: Preset / Temp / Tint  ([A] Save)", false, 1600);
                        }
                        break;
                    case 2: toggleSpotTool(); break;
                    case 3:
                        if (activeTool == EditTool::ERASE) {
                            eraseBrushR = std::clamp(eraseBrushR - 0.01f, 0.015f, 0.12f);
                            showToast("Brush size: smaller", false, 900);
                        } else if (activeTool == EditTool::WB) {
                            edit.wbTemp = std::clamp(edit.wbTemp - 5.0f, -50.0f, 50.0f);
                            if (edit.wbMode == 0) edit.wbMode = 4;
                            edit.dirty = edit.hasEdits();
                            editedPreviewDirty = true;
                        } else {
                            zoom1to1 = false;
                            activeTool = EditTool::SPOT;
                            edit.spotEnabled = true;
                            edit.spotEV = std::clamp(edit.spotEV - 0.20f, -1.5f, 1.5f);
                            edit.dirty = true;
                            editedPreviewDirty = true;
                        }
                        break;
                    case 4:
                        if (activeTool == EditTool::ERASE) {
                            eraseBrushR = std::clamp(eraseBrushR + 0.01f, 0.015f, 0.12f);
                            showToast("Brush size: larger", false, 900);
                        } else if (activeTool == EditTool::WB) {
                            edit.wbTemp = std::clamp(edit.wbTemp + 5.0f, -50.0f, 50.0f);
                            if (edit.wbMode == 0) edit.wbMode = 4;
                            edit.dirty = edit.hasEdits();
                            editedPreviewDirty = true;
                        } else {
                            zoom1to1 = false;
                            activeTool = EditTool::SPOT;
                            edit.spotEnabled = true;
                            edit.spotEV = std::clamp(edit.spotEV + 0.20f, -1.5f, 1.5f);
                            edit.dirty = true;
                            editedPreviewDirty = true;
                        }
                        break;
                    case 5: toggleCropTool(); break;
                    case 6:
                        if (activeTool == EditTool::ERASE) activeTool = EditTool::NONE;
                        else {
                            zoom1to1 = false;
                            activeTool = EditTool::ERASE;
                            showToast("AI Erase: Highlight object on screen, then press [A]", false, 2200);
                        }
                        break;
                    case 7: resetEdits(); break;
                    case 8: manualSaveNow(); break;
                    case 9:
                        if (uploader.isActive()) {
                            showToast("Upload already in progress...", false, 1500);
                        } else if (settings.gdriveUrl.empty()) {
                            showSettingsModal = true;
                            showToast("Please set Google Drive URL in Settings first", true, 2500);
                        } else if (settings.gdriveUrl.find("drive.google.com") != std::string::npos) {
                            showSettingsModal = true;
                            showToast("Use Apps Script URL (script.google.com/.../exec)!", true, 3000);
                        } else if (!imageEntries.empty()) {
                            triggerAutoSaveIfDirty();
                            uploader.startBatch(settings.gdriveUrl, imageEntries);
                            showToast("Uploading all photos to Google Drive...", false, 2200);
                        }
                        break;
                    case 10:
                        showSettingsModal = true;
                        break;
                    default: break;
                }
            };

            // Controller shortcuts for edit tools
            if (zrHeld && (kDown & HidNpadButton_L)) {
                if (activeTool == EditTool::WB) {
                    activeTool = EditTool::NONE;
                } else {
                    zoom1to1 = false;
                    activeTool = EditTool::WB;
                    if (edit.wbMode == 0 && std::abs(edit.wbTemp) < 0.5f) {
                        edit.wbMode = 1;
                        edit.dirty = true;
                        editedPreviewDirty = true;
                    }
                    showToast("White Balance: Up/Down=Preset  Left/Right=Temp  [A]Save", false, 1800);
                }
            } else if (zrHeld && (kDown & HidNpadButton_Y)) {
                toggleCropTool();
            } else if (zrHeld && (kDown & HidNpadButton_B)) {
                toggleSpotTool();
            } else if (zrHeld && (kDown & HidNpadButton_A)) {
                manualSaveNow();
            } else if (zrHeld && (kDown & HidNpadButton_X)) {
                resetEdits();
            } else if ((kDown & HidNpadButton_Y) && !zrHeld) {
                toggleAutoLight();
            } else if (kDown & HidNpadButton_Minus) {
                if (activeTool == EditTool::DENOISE) {
                    activeTool = EditTool::NONE;
                } else {
                    zoom1to1 = false;
                    activeTool = EditTool::DENOISE;
                    if (edit.noiseLevel == 0) {
                        edit.noiseLevel = 1;
                        edit.dirty = true;
                        editedPreviewDirty = true;
                    }
                    showToast("Noise Reducer Menu: Left/Right or Touch to set level", false, 1500);
                }
            } else if ((kDown & HidNpadButton_A) && !zrHeld) {
                if (activeTool == EditTool::ERASE) {
                    if (geminiEraser.isBusy()) {
                        showToast("Gemini AI is already processing...", false, 1500);
                    } else if (settings.geminiApiKey.empty()) {
                        showSettingsModal = true;
                        showToast("Set Gemini API Key in SET first!", true, 2500);
                    } else if (eraseStrokes.empty()) {
                        showToast("Touch & drag on photo to highlight object first", true, 2000);
                    } else if (!imageEntries.empty()) {
                        geminiEraser.start(settings.geminiApiKey, imageEntries[imgIdx].fullPath, eraseStrokes);
                        showToast("Sending highlight to Gemini AI...", false, 2200);
                    }
                } else if (activeTool != EditTool::NONE) {
                    activeTool = EditTool::NONE;
                    triggerAutoSaveIfDirty();
                } else if (toolbarFocus) {
                    activateToolbarIdx(toolbarIdx);
                    if (toolbarIdx != 3 && toolbarIdx != 4) toolbarFocus = false;
                } else {
                    toggleZoomAt(mainViewport.x + mainViewport.w / 2,
                                 mainViewport.y + mainViewport.h / 2);
                }
            } else if ((kDown & HidNpadButton_B) && !zrHeld) {
                if (activeTool != EditTool::NONE) {
                    activeTool = EditTool::NONE;
                } else if (toolbarFocus) {
                    toolbarFocus = false;
                } else if (zoom1to1) {
                    zoom1to1 = false;
                } else {
                    triggerAutoSaveIfDirty();
                    mode = AppMode::FOLDER_PICKER;
                }
            }

            // White Balance menu controls (Up/Down preset, Left/Right Temp, R-Stick Tint)
            if (activeTool == EditTool::WB) {
                int pDelta = 0;
                if (kDown & HidNpadButton_AnyUp) pDelta = -1;
                else if (kDown & HidNpadButton_AnyDown) pDelta = 1;
                if (pDelta != 0) {
                    int nextM = std::clamp((edit.wbMode > 3 ? 0 : edit.wbMode) + pDelta, 0, 3);
                    edit.wbMode = nextM;
                    if (nextM == 0) { edit.wbTemp = 0.0f; edit.wbTint = 0.0f; }
                    else if (nextM == 1) { edit.wbTemp = 0.0f; edit.wbTint = 0.0f; }
                    else if (nextM == 2) { edit.wbTemp = -22.0f; edit.wbTint = 0.0f; }
                    else if (nextM == 3) { edit.wbTemp =  22.0f; edit.wbTint = 0.0f; }
                    edit.dirty = edit.hasEdits();
                    editedPreviewDirty = true;
                }
                int tDelta = 0;
                if (kDown & (HidNpadButton_Left | HidNpadButton_StickLLeft)) tDelta = -5;
                else if (kDown & (HidNpadButton_Right | HidNpadButton_StickLRight)) tDelta = 5;
                if (tDelta != 0) {
                    edit.wbTemp = std::clamp(edit.wbTemp + static_cast<float>(tDelta), -50.0f, 50.0f);
                    if (edit.wbMode == 0) edit.wbMode = 4;
                    edit.dirty = edit.hasEdits();
                    editedPreviewDirty = true;
                }
                float wbRx = static_cast<float>(rstick.x) / 32767.0f;
                if (std::abs(wbRx) > 0.35f) {
                    edit.wbTint = std::clamp(edit.wbTint + wbRx * 1.2f, -30.0f, 30.0f);
                    if (edit.wbMode == 0) edit.wbMode = 4;
                    edit.dirty = edit.hasEdits();
                    editedPreviewDirty = true;
                }
            }

            // Noise Reducer menu D-Pad / Stick selection
            if (activeTool == EditTool::DENOISE) {
                int nrDelta = 0;
                if (kDown & (HidNpadButton_Left | HidNpadButton_StickLLeft)) nrDelta = -1;
                else if (kDown & (HidNpadButton_Right | HidNpadButton_StickLRight)) nrDelta = 1;
                if (nrDelta != 0) {
                    int nextLv = std::clamp(edit.noiseLevel + nrDelta, 0, 3);
                    if (nextLv != edit.noiseLevel) {
                        edit.noiseLevel = nextLv;
                        edit.dirty = edit.hasEdits();
                        editedPreviewDirty = true;
                        static const char* nrNames[4] = {"OFF", "LOW", "MED", "HIGH"};
                        showToast(std::string("Noise Reducer: ") + nrNames[edit.noiseLevel], false, 1100);
                    }
                }
            }

            // L / R move selection Left / Right across Top Toolbar Menu (press A to activate!)
            if (!zrHeld && (kDown & HidNpadButton_L)) {
                if (!toolbarFocus) { toolbarFocus = true; toolbarIdx = 10; }
                else toolbarIdx = (toolbarIdx + 10) % 11;
            } else if (!zrHeld && (kDown & HidNpadButton_R)) {
                if (!toolbarFocus) { toolbarFocus = true; toolbarIdx = 0; }
                else toolbarIdx = (toolbarIdx + 1) % 11;
            }

            // Photo navigation via D-Pad / Left Stick (auto-saves pending edits)
            int delta = 0;
            if (!zoom1to1 && activeTool == EditTool::NONE) {
                if (kDown & (HidNpadButton_Up | HidNpadButton_Left)) delta = -1;
                else if (kDown & (HidNpadButton_Down | HidNpadButton_Right)) delta = 1;
                else if ((kHeld & (HidNpadButton_Up | HidNpadButton_Left)) && now - lastNavTick > 95) delta = -1;
                else if ((kHeld & (HidNpadButton_Down | HidNpadButton_Right)) && now - lastNavTick > 95) delta = 1;
            }
            if (delta != 0 && !imageEntries.empty()) {
                int next = (imgIdx + delta + static_cast<int>(imageEntries.size())) % static_cast<int>(imageEntries.size());
                selectPhoto(next, true);
                lastNavTick = now;
            }

            // Stick & D-Pad controls for active edit tool or Zoom 1:1 pan
            const int DEADZONE = 4000;
            float lx = (std::abs(lstick.x) > DEADZONE) ? (lstick.x / 32768.0f) : 0.0f;
            float ly = (std::abs(lstick.y) > DEADZONE) ? (-lstick.y / 32768.0f) : 0.0f;
            float rx = (std::abs(rstick.x) > DEADZONE) ? (rstick.x / 32768.0f) : 0.0f;
            float ry = (std::abs(rstick.y) > DEADZONE) ? (-rstick.y / 32768.0f) : 0.0f;

            if (activeTool == EditTool::SPOT) {
                if (kHeld & HidNpadButton_Left)  lx = -0.6f;
                if (kHeld & HidNpadButton_Right) lx =  0.6f;
                if (kHeld & HidNpadButton_Up)    ry = -0.7f;
                if (kHeld & HidNpadButton_Down)  ry =  0.7f;
                bool changed = false;
                if (lx != 0.0f || ly != 0.0f) {
                    edit.spotX = std::clamp(edit.spotX + lx * 0.012f, 0.0f, 1.0f);
                    edit.spotY = std::clamp(edit.spotY + ly * 0.012f, 0.0f, 1.0f);
                    changed = true;
                }
                if (ry != 0.0f) {
                    edit.spotEV = std::clamp(edit.spotEV - ry * 0.04f, -1.5f, 1.5f);
                    changed = true;
                }
                if (rx != 0.0f) {
                    edit.spotRadius = std::clamp(edit.spotRadius + rx * 0.008f, 0.06f, 0.50f);
                    changed = true;
                }
                if (changed) {
                    edit.spotEnabled = true;
                    edit.dirty = true;
                    editedPreviewDirty = true;
                }
            } else if (activeTool == EditTool::CROP) {
                if (kHeld & HidNpadButton_Left)  lx = -0.6f;
                if (kHeld & HidNpadButton_Right) lx =  0.6f;
                if (kHeld & HidNpadButton_Up)    ly = -0.6f;
                if (kHeld & HidNpadButton_Down)  ly =  0.6f;
                if (lx != 0.0f || ly != 0.0f) {
                    edit.cropX += lx * 0.010f;
                    edit.cropY += ly * 0.010f;
                    edit.clampCrop();
                    edit.dirty = true;
                }
                if (rx != 0.0f || ry != 0.0f) {
                    float d = (std::abs(rx) >= std::abs(ry)) ? rx : -ry;
                    float oldSc = edit.cropScale;
                    float cx = edit.cropX + oldSc * 0.5f;
                    float cy = edit.cropY + oldSc * 0.5f;
                    edit.cropScale = std::clamp(oldSc + d * 0.012f, 0.20f, 1.0f);
                    edit.cropX = cx - edit.cropScale * 0.5f;
                    edit.cropY = cy - edit.cropScale * 0.5f;
                    edit.clampCrop();
                    edit.dirty = true;
                }
            } else if (zoom1to1 && fullTex) {
                float px = lx + rx;
                float py = ly + ry;
                if (kHeld & HidNpadButton_Left)  px = -1.0f;
                if (kHeld & HidNpadButton_Right) px =  1.0f;
                if (kHeld & HidNpadButton_Up)    py = -1.0f;
                if (kHeld & HidNpadButton_Down)  py =  1.0f;
                if (px != 0.0f || py != 0.0f) {
                    float speed = zlHeld ? 6.0f : 22.0f;
                    panX += px * speed;
                    panY += py * speed;
                    clampPan();
                }
            }

            // Compute current display rect for touch-to-image mapping
            SDL_Rect curDispRect = mainViewport;
            if (!imageEntries.empty()) {
                TexEntry* pv = previewCache.get(imageEntries[imgIdx].fullPath, now);
                if (pv) curDispRect = computeFitRect(pv->w, pv->h, mainViewport);
            }

            // Touch handling: Toolbar -> Sidebar -> Main Viewport
            if (touchDown && !prevTouchDown) {
                if (hitRect(tx, ty, toolbarRect)) {
                    if (hitRect(tx, ty, btnAuto)) toggleAutoLight();
                    else if (hitRect(tx, ty, btnWB)) {
                        if (activeTool == EditTool::WB) {
                            activeTool = EditTool::NONE;
                        } else {
                            zoom1to1 = false;
                            activeTool = EditTool::WB;
                            if (edit.wbMode == 0 && std::abs(edit.wbTemp) < 0.5f) {
                                edit.wbMode = 1;
                                edit.dirty = true;
                                editedPreviewDirty = true;
                            }
                            showToast("White Balance: Preset / Temp / Tint  ([A] Save)", false, 1600);
                        }
                    }
                    else if (hitRect(tx, ty, btnSpot)) toggleSpotTool();
                    else if (hitRect(tx, ty, btnSpotSub)) {
                        if (activeTool == EditTool::ERASE) {
                            eraseBrushR = std::clamp(eraseBrushR - 0.01f, 0.015f, 0.12f);
                            showToast("Brush size: smaller", false, 900);
                        } else if (activeTool == EditTool::WB) {
                            edit.wbTemp = std::clamp(edit.wbTemp - 5.0f, -50.0f, 50.0f);
                            if (edit.wbMode == 0) edit.wbMode = 4;
                            edit.dirty = edit.hasEdits();
                            editedPreviewDirty = true;
                        } else {
                            zoom1to1 = false;
                            activeTool = EditTool::SPOT;
                            edit.spotEnabled = true;
                            edit.spotEV = std::clamp(edit.spotEV - 0.20f, -1.5f, 1.5f);
                            edit.dirty = true;
                            editedPreviewDirty = true;
                        }
                    } else if (hitRect(tx, ty, btnSpotAdd)) {
                        if (activeTool == EditTool::ERASE) {
                            eraseBrushR = std::clamp(eraseBrushR + 0.01f, 0.015f, 0.12f);
                            showToast("Brush size: larger", false, 900);
                        } else if (activeTool == EditTool::WB) {
                            edit.wbTemp = std::clamp(edit.wbTemp + 5.0f, -50.0f, 50.0f);
                            if (edit.wbMode == 0) edit.wbMode = 4;
                            edit.dirty = edit.hasEdits();
                            editedPreviewDirty = true;
                        } else {
                            zoom1to1 = false;
                            activeTool = EditTool::SPOT;
                            edit.spotEnabled = true;
                            edit.spotEV = std::clamp(edit.spotEV + 0.20f, -1.5f, 1.5f);
                            edit.dirty = true;
                            editedPreviewDirty = true;
                        }
                    } else if (hitRect(tx, ty, btnCrop)) toggleCropTool();
                    else if (hitRect(tx, ty, btnErase)) {
                        if (activeTool == EditTool::ERASE) {
                            activeTool = EditTool::NONE;
                        } else {
                            zoom1to1 = false;
                            activeTool = EditTool::ERASE;
                            showToast("AI Erase: Highlight object on screen, then press [A]", false, 2200);
                        }
                    }
                    else if (hitRect(tx, ty, btnReset)) resetEdits();
                    else if (hitRect(tx, ty, btnSave)) manualSaveNow();
                    else if (hitRect(tx, ty, btnSettings)) {
                        showSettingsModal = true;
                    } else if (hitRect(tx, ty, btnUpload)) {
                        if (uploader.isActive()) {
                            showToast("Upload already in progress...", false, 1500);
                        } else if (settings.gdriveUrl.empty()) {
                            showSettingsModal = true;
                            showToast("Please set Google Drive URL in Settings first", true, 2500);
                        } else if (!imageEntries.empty()) {
                            triggerAutoSaveIfDirty();
                            uploader.startBatch(settings.gdriveUrl, imageEntries);
                            showToast("Uploading all photos to Google Drive...", false, 2200);
                        }
                    }
                } else if (tx < SIDEBAR_W && ty >= HEADER_H && ty < SCREEN_H - FOOTER_H) {
                    sidebarTouching = true;
                    sidebarLastY = ty;
                    sidebarDragDist = 0.0f;
                    sidebarVelocity = 0.0f;
                    draggingMain = draggingSpot = draggingCrop = paintingErase = false;
                } else if (activeTool == EditTool::WB &&
                           hitRect(tx, ty, {SCREEN_W - 446, SCREEN_H - FOOTER_H - 160, 428, 148})) {
                    int mx = SCREEN_W - 446;
                    int my = SCREEN_H - FOOTER_H - 160;
                    for (int m = 0; m < 4; ++m) {
                        SDL_Rect b = {mx + 14 + m * 100, my + 50, 94, 42};
                        if (hitRect(tx, ty, b)) {
                            edit.wbMode = m;
                            if (m == 0 || m == 1) { edit.wbTemp = 0.0f; edit.wbTint = 0.0f; }
                            else if (m == 2) { edit.wbTemp = -22.0f; edit.wbTint = 0.0f; }
                            else if (m == 3) { edit.wbTemp =  22.0f; edit.wbTint = 0.0f; }
                            edit.dirty = edit.hasEdits();
                            editedPreviewDirty = true;
                            break;
                        }
                    }
                    SDL_Rect bCool = {mx + 14,  my + 102, 92, 34};
                    SDL_Rect bWarm = {mx + 114, my + 102, 92, 34};
                    if (hitRect(tx, ty, bCool)) {
                        edit.wbTemp = std::clamp(edit.wbTemp - 5.0f, -50.0f, 50.0f);
                        if (edit.wbMode == 0) edit.wbMode = 4;
                        edit.dirty = edit.hasEdits();
                        editedPreviewDirty = true;
                    } else if (hitRect(tx, ty, bWarm)) {
                        edit.wbTemp = std::clamp(edit.wbTemp + 5.0f, -50.0f, 50.0f);
                        if (edit.wbMode == 0) edit.wbMode = 4;
                        edit.dirty = edit.hasEdits();
                        editedPreviewDirty = true;
                    }
                } else if (activeTool == EditTool::DENOISE &&
                           hitRect(tx, ty, {SCREEN_W - 436, SCREEN_H - FOOTER_H - 134, 418, 122})) {
                    int mx = SCREEN_W - 436;
                    int my = SCREEN_H - FOOTER_H - 134;
                    for (int lv = 0; lv < 4; ++lv) {
                        SDL_Rect b = {mx + 14 + lv * 98, my + 56, 90, 44};
                        if (hitRect(tx, ty, b)) {
                            edit.noiseLevel = lv;
                            edit.dirty = edit.hasEdits();
                            editedPreviewDirty = true;
                            static const char* nrNames[4] = {"OFF", "LOW", "MED", "HIGH"};
                            showToast(std::string("Noise Reducer: ") + nrNames[lv], false, 1100);
                            break;
                        }
                    }
                } else if (activeTool == EditTool::ERASE && !eraseStrokes.empty() &&
                           hitRect(tx, ty, {SCREEN_W - 356, SCREEN_H - FOOTER_H - 64, 338, 48})) {
                    if (geminiEraser.isBusy()) {
                        showToast("Gemini AI is already processing...", false, 1500);
                    } else if (settings.geminiApiKey.empty()) {
                        showSettingsModal = true;
                        showToast("Set Gemini API Key in SET first!", true, 2500);
                    } else if (!imageEntries.empty()) {
                        geminiEraser.start(settings.geminiApiKey, imageEntries[imgIdx].fullPath, eraseStrokes);
                        showToast("Sending highlight to Gemini AI...", false, 2200);
                    }
                } else if (hitRect(tx, ty, mainViewport)) {
                    sidebarTouching = false;
                    if (activeTool == EditTool::ERASE && curDispRect.w > 0 && curDispRect.h > 0) {
                        paintingErase = true;
                        float nx = std::clamp(static_cast<float>(tx - curDispRect.x) / curDispRect.w, 0.0f, 1.0f);
                        float ny = std::clamp(static_cast<float>(ty - curDispRect.y) / curDispRect.h, 0.0f, 1.0f);
                        eraseStrokes.push_back({nx, ny, eraseBrushR});
                        lastEraseX = nx;
                        lastEraseY = ny;
                    } else if (activeTool == EditTool::SPOT && curDispRect.w > 0 && curDispRect.h > 0) {
                        draggingSpot = true;
                        edit.spotX = std::clamp(static_cast<float>(tx - curDispRect.x) / curDispRect.w, 0.0f, 1.0f);
                        edit.spotY = std::clamp(static_cast<float>(ty - curDispRect.y) / curDispRect.h, 0.0f, 1.0f);
                        edit.spotEnabled = true;
                        edit.dirty = true;
                        editedPreviewDirty = true;
                    } else if (activeTool == EditTool::CROP) {
                        draggingCrop = true;
                    } else {
                        int dist = std::abs(tx - lastMainTapX) + std::abs(ty - lastMainTapY);
                        if ((now - lastMainTapTick) < 350 && dist < 56) {
                            toggleZoomAt(tx, ty);
                            lastMainTapTick = 0;
                            draggingMain = false;
                        } else {
                            lastMainTapTick = now;
                            lastMainTapX = tx;
                            lastMainTapY = ty;
                            draggingMain = (zoom1to1 && fullTex != nullptr);
                        }
                    }
                }
            } else if (touchDown && prevTouchDown) {
                if (sidebarTouching) {
                    float dy = static_cast<float>(ty - sidebarLastY);
                    sidebarDragDist += std::abs(dy);
                    thumbScrollPx = std::clamp(thumbScrollPx - dy, 0.0f, maxThumbScrollPx());
                    sidebarVelocity = sidebarVelocity * 0.4f + (-dy) * 0.6f;
                    sidebarLastY = ty;
                    scheduleVisibleThumbs();
                } else if (paintingErase && activeTool == EditTool::ERASE && curDispRect.w > 0 && curDispRect.h > 0) {
                    float nx = std::clamp(static_cast<float>(tx - curDispRect.x) / curDispRect.w, 0.0f, 1.0f);
                    float ny = std::clamp(static_cast<float>(ty - curDispRect.y) / curDispRect.h, 0.0f, 1.0f);
                    float dx = nx - lastEraseX;
                    float dy = ny - lastEraseY;
                    float dist = std::sqrt(dx * dx + dy * dy);
                    float step = std::max(0.008f, eraseBrushR * 0.35f);
                    if (dist >= step && eraseStrokes.size() < 2500) {
                        int nSteps = std::min(16, static_cast<int>(std::ceil(dist / step)));
                        for (int s = 1; s <= nSteps; ++s) {
                            float t = static_cast<float>(s) / nSteps;
                            eraseStrokes.push_back({lastEraseX + dx * t, lastEraseY + dy * t, eraseBrushR});
                        }
                        lastEraseX = nx;
                        lastEraseY = ny;
                    }
                } else if (draggingSpot && curDispRect.w > 0 && curDispRect.h > 0) {
                    edit.spotX = std::clamp(static_cast<float>(tx - curDispRect.x) / curDispRect.w, 0.0f, 1.0f);
                    edit.spotY = std::clamp(static_cast<float>(ty - curDispRect.y) / curDispRect.h, 0.0f, 1.0f);
                    edit.dirty = true;
                    editedPreviewDirty = true;
                } else if (draggingCrop && curDispRect.w > 0 && curDispRect.h > 0) {
                    float dxN = static_cast<float>(tx - prevTx) / curDispRect.w;
                    float dyN = static_cast<float>(ty - prevTy) / curDispRect.h;
                    edit.cropX += dxN;
                    edit.cropY += dyN;
                    edit.clampCrop();
                    edit.dirty = true;
                } else if (draggingMain && zoom1to1 && fullTex) {
                    panX -= static_cast<float>(tx - prevTx);
                    panY -= static_cast<float>(ty - prevTy);
                    clampPan();
                }
            } else if (!touchDown) {
                if (sidebarTouching) {
                    if (sidebarDragDist <= 12.0f) {
                        float relY = (prevTy - HEADER_H - SIDEBAR_PAD_TOP) + thumbScrollPx;
                        int idx = static_cast<int>(relY / THUMB_SLOT);
                        if (relY >= 0.0f && idx >= 0 && idx < static_cast<int>(imageEntries.size())) {
                            selectPhoto(idx, false);
                        }
                        sidebarVelocity = 0.0f;
                    }
                    sidebarTouching = false;
                }
                draggingMain = draggingSpot = draggingCrop = paintingErase = false;
            }

            if (!sidebarTouching && std::abs(sidebarVelocity) > 0.35f) {
                thumbScrollPx = std::clamp(thumbScrollPx + sidebarVelocity, 0.0f, maxThumbScrollPx());
                sidebarVelocity *= 0.90f;
                if (thumbScrollPx <= 0.0f || thumbScrollPx >= maxThumbScrollPx()) sidebarVelocity = 0.0f;
                scheduleVisibleThumbs();
            }
        }

        prevTouchDown = touchDown;
        prevTx = tx;
        prevTy = ty;

        // ==================== RENDERING ====================
        SDL_SetRenderDrawColor(renderer, 16, 20, 30, 255);
        SDL_RenderClear(renderer);

        SDL_Color white   = {241, 245, 249, 255};
        SDL_Color muted   = {148, 163, 184, 255};
        SDL_Color accent  = {56, 189, 248, 255};
        SDL_Color emerald = {52, 211, 153, 255};
        SDL_Color amber   = {251, 191, 36, 255};
        SDL_Color rose    = {244, 63, 94, 255};

        SDL_Rect header = {0, 0, SCREEN_W, HEADER_H};
        SDL_SetRenderDrawColor(renderer, 24, 30, 46, 255);
        SDL_RenderFillRect(renderer, &header);

        if (mode == AppMode::FOLDER_PICKER) {
            std::string hdrTitle = (currentDir == "STORAGE://") ? "Photo Up v2.1  |  Select Storage (SD / USB OTG)" : ("Photo Up v2.1  |  " + currentDir);
            drawText(renderer, hdrTitle, 24, 16, 2, white, SCREEN_W - 256);

            SDL_Rect btnStorageHdr = {SCREEN_W - 220, 8, 200, 32};
            bool hasUsb = (lastUsbCount > 0);
            SDL_SetRenderDrawColor(renderer, hasUsb ? 5 : 34, hasUsb ? 150 : 44, hasUsb ? 105 : 66, 255);
            SDL_RenderFillRect(renderer, &btnStorageHdr);
            drawThickRect(renderer, btnStorageHdr, 1, hasUsb ? white : SDL_Color{71, 85, 105, 255});
            std::string usbLbl = hasUsb ? ("USB OTG: " + std::to_string(lastUsbCount)) : "[X] SD / USB";
            drawText(renderer, usbLbl, btnStorageHdr.x + 12, btnStorageHdr.y + 8, 2, white, btnStorageHdr.w - 16);

            if (allEntries.empty()) {
                drawText(renderer, "No folders or images (JPG/PNG/BMP/WEBP) found.", 40, 120, 2, muted);
            } else {
                int y = HEADER_H + 8;
                for (int i = 0; i < BROWSER_VISIBLE_ROWS; ++i) {
                    int idx = pickerScroll + i;
                    if (idx >= static_cast<int>(allEntries.size())) break;
                    const auto& item = allEntries[idx];
                    SDL_Rect row = {20, y, SCREEN_W - 40, BROWSER_ROW_H - 4};
                    if (idx == pickerIdx) SDL_SetRenderDrawColor(renderer, 37, 99, 235, 195);
                    else SDL_SetRenderDrawColor(renderer, 26, 33, 50, 185);
                    SDL_RenderFillRect(renderer, &row);

                    std::string prefix = item.isDir ? "[DIR] " : "[IMG] ";
                    drawText(renderer, prefix + item.name, 36, y + 12, 2, item.isDir ? amber : white, SCREEN_W - 260);
                    if (!item.isDir) {
                        drawText(renderer, formatSize(item.size), SCREEN_W - 200, y + 12, 2, muted, 170);
                    }
                    y += BROWSER_ROW_H;
                }
            }

            SDL_Rect footer = {0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H};
            SDL_SetRenderDrawColor(renderer, 24, 30, 46, 255);
            SDL_RenderFillRect(renderer, &footer);
            std::string fpFoot;
            if (currentDir == "STORAGE://") {
                char fb[128];
                if (g_usbReady) {
                    u32 physCnt = usbHsFsGetPhysicalDeviceCount();
                    std::snprintf(fb, sizeof(fb), "USB Phys:%u Mount:%zu (FAT/exFAT/NTFS/EXT) | [A]Open [-]Rescan [+]Exit", physCnt, lastUsbCount);
                } else {
                    std::snprintf(fb, sizeof(fb), "USB Init Err 0x%X (Launch Hold-R Full RAM)  |  [-]Retry  [+]Exit", static_cast<unsigned>(g_usbInitRc));
                }
                fpFoot = fb;
            } else {
                fpFoot = "[A]Open [B]Up [X]SD/USB [-]RescanUSB [Y]ViewFolder [L/R]Jump [+]Exit";
            }
            drawText(renderer, fpFoot, 24, SCREEN_H - 34, 2, muted, SCREEN_W - 48);
        } else if (!imageEntries.empty()) {
            const auto& curEntry = imageEntries[imgIdx];
            TexEntry* pv = previewCache.get(curEntry.fullPath, now);
            TexEntry* tb = thumbCache.get(curEntry.fullPath, now);

            char idxBuf[128];
            std::snprintf(idxBuf, sizeof(idxBuf), "%d / %d  |  %s",
                          imgIdx + 1, static_cast<int>(imageEntries.size()), curEntry.name.c_str());
            drawText(renderer, idxBuf, 20, 16, 2, white, 700);

            int ow = fullTex ? fullW : (pv ? pv->origW : (tb ? tb->origW : 0));
            int oh = fullTex ? fullH : (pv ? pv->origH : (tb ? tb->origH : 0));
            char metaBuf[128];
            if (ow > 0 && oh > 0) {
                std::snprintf(metaBuf, sizeof(metaBuf), "%dx%d  %s  |  %s",
                              ow, oh, formatSize(curEntry.size).c_str(),
                              zoom1to1 ? (loadingFull ? "LOADING 1:1" : "ZOOM 1:1")
                                       : (edit.hasEdits() ? "EDITED" : "FIT"));
            } else {
                std::snprintf(metaBuf, sizeof(metaBuf), "%s  |  FIT", formatSize(curEntry.size).c_str());
            }
            drawText(renderer, metaBuf, 740, 16, 2, (zoom1to1 || edit.hasEdits()) ? emerald : accent, SCREEN_W - 760);

            // Top Edit Toolbar (touch-friendly buttons!)
            SDL_SetRenderDrawColor(renderer, 20, 26, 40, 255);
            SDL_RenderFillRect(renderer, &toolbarRect);
            SDL_SetRenderDrawColor(renderer, 42, 54, 78, 255);
            SDL_RenderDrawLine(renderer, SIDEBAR_W, HEADER_H + TOOLBAR_H, SCREEN_W, HEADER_H + TOOLBAR_H);

            auto drawBtn = [&](const SDL_Rect& r, const std::string& lbl, bool active, SDL_Color activeCol) {
                if (active) SDL_SetRenderDrawColor(renderer, activeCol.r, activeCol.g, activeCol.b, 220);
                else SDL_SetRenderDrawColor(renderer, 34, 44, 66, 255);
                SDL_RenderFillRect(renderer, &r);
                drawThickRect(renderer, r, 1, active ? white : SDL_Color{71, 85, 105, 255});
                drawText(renderer, lbl, r.x + 12, r.y + 8, 2, active ? SDL_Color{15, 23, 42, 255} : white, r.w - 16);
            };

            drawBtn(btnAuto, "AUTO", edit.autoLight, emerald);
            drawBtn(btnWB, "WB", activeTool == EditTool::WB || edit.wbMode != 0 || std::abs(edit.wbTemp) > 0.5f, accent);
            drawBtn(btnSpot, "SPOT", activeTool == EditTool::SPOT || edit.spotEnabled, amber);
            drawBtn(btnSpotSub, "-", false, amber);
            drawBtn(btnSpotAdd, "+", false, amber);
            drawBtn(btnCrop, "CROP", activeTool == EditTool::CROP || (edit.cropEnabled && edit.cropScale < 0.995f), accent);
            drawBtn(btnErase, geminiEraser.isBusy() ? "AI..." : "ERASE", activeTool == EditTool::ERASE || geminiEraser.isBusy(), rose);
            drawBtn(btnReset, "RST", false, muted);
            drawBtn(btnSave, saver.isSaving() ? "SAVING" : "SAVE", edit.dirty, emerald);
            drawBtn(btnUpload, upStat.active ? "UP..." : "UPLOAD", upStat.active, accent);
            drawBtn(btnSettings, "SET", showSettingsModal, amber);
            if (toolbarFocus) {
                const SDL_Rect tRects[11] = {
                    btnAuto, btnWB, btnSpot, btnSpotSub, btnSpotAdd,
                    btnCrop, btnErase, btnReset, btnSave, btnUpload, btnSettings
                };
                drawThickRect(renderer, tRects[toolbarIdx], 3, amber);
            }

            // Show live Spot EV readout right next to RST when Spot is enabled
            if (edit.spotEnabled) {
                char evBuf[32];
                std::snprintf(evBuf, sizeof(evBuf), "EV:%+.1f", edit.spotEV);
                drawText(renderer, evBuf, btnReset.x + btnReset.w + 14, btnY + 8, 2, amber);
            } else if (edit.cropEnabled && edit.cropScale < 0.995f) {
                char crBuf[32];
                std::snprintf(crBuf, sizeof(crBuf), "CROP:%d%%", static_cast<int>(std::round(edit.cropScale * 100.0f)));
                drawText(renderer, crBuf, btnReset.x + btnReset.w + 14, btnY + 8, 2, accent);
            } else if (edit.noiseLevel > 0) {
                static const char* nrLabels[4] = {"OFF", "LOW", "MED", "HIGH"};
                drawText(renderer, std::string("NR:") + nrLabels[edit.noiseLevel], btnReset.x + btnReset.w + 14, btnY + 8, 2, emerald);
            } else if (edit.wbMode != 0 || std::abs(edit.wbTemp) > 0.5f) {
                char wbuf[32];
                if (edit.wbMode == 1 && std::abs(edit.wbTemp) < 0.5f) std::snprintf(wbuf, sizeof(wbuf), "WB:AUTO");
                else std::snprintf(wbuf, sizeof(wbuf), "WB:%+.0f", edit.wbTemp);
                drawText(renderer, wbuf, btnReset.x + btnReset.w + 10, btnY + 8, 2, accent);
            }

            // Left Thumbnail Sidebar
            SDL_SetRenderDrawColor(renderer, 20, 26, 40, 255);
            SDL_RenderFillRect(renderer, &sidebarRect);
            SDL_RenderSetClipRect(renderer, &sidebarRect);

            int n = static_cast<int>(imageEntries.size());
            int firstDraw = std::max(0, static_cast<int>(thumbScrollPx / THUMB_SLOT) - 1);
            int lastDraw  = std::min(n - 1, static_cast<int>((thumbScrollPx + sidebarRect.h) / THUMB_SLOT) + 1);

            for (int idx = firstDraw; idx <= lastDraw; ++idx) {
                int sy = HEADER_H + SIDEBAR_PAD_TOP + idx * THUMB_SLOT - static_cast<int>(std::round(thumbScrollPx));
                SDL_Rect slot = {16, sy, THUMB_W, THUMB_H};
                SDL_SetRenderDrawColor(renderer, 12, 16, 26, 255);
                SDL_RenderFillRect(renderer, &slot);

                TexEntry* te = thumbCache.get(imageEntries[idx].fullPath, now);
                if (te && te->tex) {
                    SDL_Rect dst = {
                        slot.x + (slot.w - te->w) / 2,
                        slot.y + (slot.h - te->h) / 2,
                        te->w, te->h
                    };
                    SDL_RenderCopy(renderer, te->tex, nullptr, &dst);
                } else {
                    drawText(renderer, "...", slot.x + 76, slot.y + 48, 2, muted);
                }

                SDL_Rect badge = {slot.x + 4, slot.y + slot.h - 22, 50, 18};
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 180);
                SDL_RenderFillRect(renderer, &badge);
                char numBuf[16];
                std::snprintf(numBuf, sizeof(numBuf), "#%d", idx + 1);
                drawText(renderer, numBuf, badge.x + 6, badge.y + 5, 1, white);

                if (idx == imgIdx) drawThickRect(renderer, slot, 3, accent);
                else drawThickRect(renderer, slot, 1, {51, 65, 85, 255});
            }

            float maxSc = maxThumbScrollPx();
            if (maxSc > 1.0f) {
                float totalH = maxSc + sidebarRect.h;
                int barH = std::max(28, static_cast<int>((sidebarRect.h / totalH) * (sidebarRect.h - 16)));
                int barY = HEADER_H + 8 + static_cast<int>((thumbScrollPx / maxSc) * (sidebarRect.h - 16 - barH));
                SDL_Rect track = {SIDEBAR_W - 10, HEADER_H + 8, 5, sidebarRect.h - 16};
                SDL_SetRenderDrawColor(renderer, 34, 44, 66, 255);
                SDL_RenderFillRect(renderer, &track);
                SDL_Rect bar = {SIDEBAR_W - 10, barY, 5, barH};
                SDL_SetRenderDrawColor(renderer, sidebarTouching ? emerald.r : accent.r,
                                                 sidebarTouching ? emerald.g : accent.g,
                                                 sidebarTouching ? emerald.b : accent.b, 255);
                SDL_RenderFillRect(renderer, &bar);
            }
            SDL_RenderSetClipRect(renderer, nullptr);

            SDL_SetRenderDrawColor(renderer, 45, 58, 82, 255);
            SDL_RenderDrawLine(renderer, SIDEBAR_W, HEADER_H, SIDEBAR_W, SCREEN_H - FOOTER_H);

            // Main Viewport
            SDL_SetRenderDrawColor(renderer, 10, 13, 22, 255);
            SDL_RenderFillRect(renderer, &mainViewport);

            if (zoom1to1 && fullTex) {
                int srcW = std::min(fullW, mainViewport.w);
                int srcH = std::min(fullH, mainViewport.h);
                SDL_Rect src = {
                    static_cast<int>(std::round(panX)),
                    static_cast<int>(std::round(panY)),
                    srcW, srcH
                };
                SDL_Rect dst = {
                    mainViewport.x + (mainViewport.w - srcW) / 2,
                    mainViewport.y + (mainViewport.h - srcH) / 2,
                    srcW, srcH
                };
                SDL_RenderCopy(renderer, fullTex, &src, &dst);

                SDL_Rect zBadge = {mainViewport.x + mainViewport.w - 156, mainViewport.y + 10, 144, 32};
                SDL_SetRenderDrawColor(renderer, 5, 150, 105, 225);
                SDL_RenderFillRect(renderer, &zBadge);
                drawText(renderer, "ZOOM 1:1", zBadge.x + 12, zBadge.y + 8, 2, white);
            } else {
                SDL_Texture* showTex = editedPreviewTex ? editedPreviewTex
                                     : ((pv && pv->tex) ? pv->tex : ((tb && tb->tex) ? tb->tex : nullptr));
                int sw = editedPreviewTex ? editedPreviewW : ((pv && pv->tex) ? pv->w : (tb ? tb->w : 0));
                int sh = editedPreviewTex ? editedPreviewH : ((pv && pv->tex) ? pv->h : (tb ? tb->h : 0));

                if (showTex && sw > 0 && sh > 0) {
                    SDL_Rect dst = computeFitRect(sw, sh, mainViewport);
                    SDL_RenderCopy(renderer, showTex, nullptr, &dst);

                    // Draw translucent red highlight brush strokes while ERASE tool is active
                    if (activeTool == EditTool::ERASE && !eraseStrokes.empty()) {
                        SDL_SetRenderDrawColor(renderer, 244, 63, 94, 130);
                        int minD = std::min(dst.w, dst.h);
                        for (const auto& dot : eraseStrokes) {
                            int cx = dst.x + static_cast<int>(std::round(dot.x * dst.w));
                            int cy = dst.y + static_cast<int>(std::round(dot.y * dst.h));
                            int rad = std::max(5, static_cast<int>(std::round(dot.r * minD)));
                            for (int dy = -rad; dy <= rad; dy += 2) {
                                int span = static_cast<int>(std::sqrt(std::max(0, rad * rad - dy * dy)));
                                SDL_Rect strip = {cx - span, cy + dy, span * 2, 2};
                                SDL_RenderFillRect(renderer, &strip);
                            }
                        }
                    }

                    // Draw Spot Light circle ring while Spot tool is active
                    if (activeTool == EditTool::SPOT && edit.spotEnabled) {
                        int scx = dst.x + static_cast<int>(std::round(edit.spotX * dst.w));
                        int scy = dst.y + static_cast<int>(std::round(edit.spotY * dst.h));
                        int srad = static_cast<int>(std::round(edit.spotRadius * std::min(dst.w, dst.h)));
                        drawCircleOutline(renderer, scx, scy, srad, amber);
                        drawCircleOutline(renderer, scx, scy, 5, white);
                    }

                    // Draw Aspect-Locked Crop overlay when Crop is active or cropped
                    if (activeTool == EditTool::CROP || (edit.cropEnabled && edit.cropScale < 0.995f)) {
                        SDL_Rect cr = {
                            dst.x + static_cast<int>(std::round(edit.cropX * dst.w)),
                            dst.y + static_cast<int>(std::round(edit.cropY * dst.h)),
                            std::max(10, static_cast<int>(std::round(edit.cropScale * dst.w))),
                            std::max(10, static_cast<int>(std::round(edit.cropScale * dst.h)))
                        };
                        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 140);
                        SDL_Rect tDim = {dst.x, dst.y, dst.w, cr.y - dst.y};
                        SDL_Rect bDim = {dst.x, cr.y + cr.h, dst.w, (dst.y + dst.h) - (cr.y + cr.h)};
                        SDL_Rect lDim = {dst.x, cr.y, cr.x - dst.x, cr.h};
                        SDL_Rect rDim = {cr.x + cr.w, cr.y, (dst.x + dst.w) - (cr.x + cr.w), cr.h};
                        if (tDim.h > 0) SDL_RenderFillRect(renderer, &tDim);
                        if (bDim.h > 0) SDL_RenderFillRect(renderer, &bDim);
                        if (lDim.w > 0) SDL_RenderFillRect(renderer, &lDim);
                        if (rDim.w > 0) SDL_RenderFillRect(renderer, &rDim);

                        SDL_SetRenderDrawColor(renderer, 255, 255, 255, 90);
                        SDL_RenderDrawLine(renderer, cr.x + cr.w / 3, cr.y, cr.x + cr.w / 3, cr.y + cr.h);
                        SDL_RenderDrawLine(renderer, cr.x + (cr.w * 2) / 3, cr.y, cr.x + (cr.w * 2) / 3, cr.y + cr.h);
                        SDL_RenderDrawLine(renderer, cr.x, cr.y + cr.h / 3, cr.x + cr.w, cr.y + cr.h / 3);
                        SDL_RenderDrawLine(renderer, cr.x, cr.y + (cr.h * 2) / 3, cr.x + cr.w, cr.y + (cr.h * 2) / 3);
                        drawThickRect(renderer, cr, 3, accent);
                    }
                } else {
                    drawText(renderer, "Loading...", mainViewport.x + mainViewport.w / 2 - 80,
                             mainViewport.y + mainViewport.h / 2 - 8, 2, muted);
                }
            }

            // Bottom Button Bar
            SDL_Rect footer = {0, SCREEN_H - FOOTER_H, SCREEN_W, FOOTER_H};
            SDL_SetRenderDrawColor(renderer, 24, 30, 46, 255);
            SDL_RenderFillRect(renderer, &footer);
            SDL_SetRenderDrawColor(renderer, 45, 58, 82, 255);
            SDL_RenderDrawLine(renderer, 0, SCREEN_H - FOOTER_H, SCREEN_W, SCREEN_H - FOOTER_H);

            // Floating "[A] Remove (Gemini)" action button in ERASE mode
            if (activeTool == EditTool::ERASE && !eraseStrokes.empty()) {
                SDL_Rect goBtn = {SCREEN_W - 356, SCREEN_H - FOOTER_H - 64, 338, 48};
                SDL_SetRenderDrawColor(renderer, 225, 29, 72, 240);
                SDL_RenderFillRect(renderer, &goBtn);
                drawThickRect(renderer, goBtn, 2, white);
                drawText(renderer, "[A] Remove (Gemini)", goBtn.x + 10, goBtn.y + 16, 2, white, goBtn.w - 16);
            }

            // Live Gemini AI processing banner
            if (geminiEraser.isBusy()) {
                SDL_Rect gbox = {SCREEN_W - 440, HEADER_H + TOOLBAR_H + 10, 422, 46};
                SDL_SetRenderDrawColor(renderer, 48, 16, 36, 235);
                SDL_RenderFillRect(renderer, &gbox);
                drawThickRect(renderer, gbox, 2, rose);
                drawText(renderer, "Gemini AI: Removing object...", gbox.x + 14, gbox.y + 15, 2, white, gbox.w - 24);
            }

            // Floating White Balance Menu overlay
            if (activeTool == EditTool::WB) {
                SDL_Rect wbBox = {SCREEN_W - 446, SCREEN_H - FOOTER_H - 160, 428, 148};
                SDL_SetRenderDrawColor(renderer, 18, 26, 44, 240);
                SDL_RenderFillRect(renderer, &wbBox);
                drawThickRect(renderer, wbBox, 2, accent);
                drawText(renderer, "White Balance (WB)", wbBox.x + 14, wbBox.y + 14, 2, white);

                static const char* wbLabels[4] = {"OFF", "AUTO", "COOL", "WARM"};
                for (int m = 0; m < 4; ++m) {
                    SDL_Rect b = {wbBox.x + 14 + m * 100, wbBox.y + 50, 94, 42};
                    bool sel = (edit.wbMode == m);
                    SDL_SetRenderDrawColor(renderer, sel ? accent.r : 34, sel ? accent.g : 44, sel ? accent.b : 66, 255);
                    SDL_RenderFillRect(renderer, &b);
                    drawThickRect(renderer, b, sel ? 2 : 1, sel ? white : SDL_Color{71, 85, 105, 255});
                    drawText(renderer, wbLabels[m], b.x + 12, b.y + 13, 2, sel ? SDL_Color{15, 23, 42, 255} : white);
                }

                SDL_Rect bCool = {wbBox.x + 14,  wbBox.y + 102, 92, 34};
                SDL_Rect bWarm = {wbBox.x + 114, wbBox.y + 102, 92, 34};
                SDL_SetRenderDrawColor(renderer, 30, 64, 135, 255);
                SDL_RenderFillRect(renderer, &bCool);
                drawText(renderer, "COOL-", bCool.x + 6, bCool.y + 9, 2, white);
                SDL_SetRenderDrawColor(renderer, 180, 83, 9, 255);
                SDL_RenderFillRect(renderer, &bWarm);
                drawText(renderer, "WARM+", bWarm.x + 6, bWarm.y + 9, 2, white);

                char tline[48];
                std::snprintf(tline, sizeof(tline), "T:%+.0f C:%+.0f", edit.wbTemp, edit.wbTint);
                drawText(renderer, tline, wbBox.x + 220, wbBox.y + 111, 2, amber, 200);
            }

            // Floating Noise Reducer Menu overlay (bottom-right so photo stays clearly visible)
            if (activeTool == EditTool::DENOISE) {
                SDL_Rect nrBox = {SCREEN_W - 436, SCREEN_H - FOOTER_H - 134, 418, 122};
                SDL_SetRenderDrawColor(renderer, 18, 26, 44, 240);
                SDL_RenderFillRect(renderer, &nrBox);
                drawThickRect(renderer, nrBox, 2, emerald);
                drawText(renderer, "Noise Reducer (NR)", nrBox.x + 14, nrBox.y + 14, 2, white);
                static const char* nrLabels[4] = {"OFF", "LOW", "MED", "HIGH"};
                for (int lv = 0; lv < 4; ++lv) {
                    SDL_Rect b = {nrBox.x + 14 + lv * 98, nrBox.y + 56, 90, 44};
                    bool sel = (edit.noiseLevel == lv);
                    SDL_SetRenderDrawColor(renderer, sel ? emerald.r : 34, sel ? emerald.g : 44, sel ? emerald.b : 66, 255);
                    SDL_RenderFillRect(renderer, &b);
                    drawThickRect(renderer, b, sel ? 2 : 1, sel ? white : SDL_Color{71, 85, 105, 255});
                    drawText(renderer, nrLabels[lv], b.x + 14, b.y + 14, 2, sel ? SDL_Color{15, 23, 42, 255} : white);
                }
            }

            if (activeTool == EditTool::SPOT) {
                drawText(renderer, "[L/Touch]MoveSpot [R-Y/+-]Light [R-X]Size [A]Done&Save [B]Exit",
                         18, SCREEN_H - 34, 2, amber, SCREEN_W - 36);
            } else if (activeTool == EditTool::CROP) {
                drawText(renderer, "[L/Drag]MoveCrop [R-Stick]Zoom(SameRatio) [A]Done&Save [B]Exit",
                         18, SCREEN_H - 34, 2, accent, SCREEN_W - 36);
            } else if (activeTool == EditTool::DENOISE) {
                drawText(renderer, "[Left/Right/Touch]NR Level (OFF/LOW/MED/HIGH) [A]Save [B/-]Close",
                         18, SCREEN_H - 34, 2, emerald, SCREEN_W - 36);
            } else if (activeTool == EditTool::ERASE) {
                drawText(renderer, "[Touch/Drag]Highlight [+/-]Brush [A]Remove(Gemini) [RST]Clear [B]Exit",
                         18, SCREEN_H - 34, 2, rose, SCREEN_W - 36);
            } else if (activeTool == EditTool::WB) {
                drawText(renderer, "[Up/Down]Preset [Left/Right/+-]Temp [R-Stick]Tint [A]Save [B]Close",
                         18, SCREEN_H - 34, 2, accent, SCREEN_W - 36);
            } else if (zoom1to1) {
                drawText(renderer, "[Stick/Drag]Pan [A/2xTap]Fit [X]Del [ZL+X]Undo [B]Back [+]Exit",
                         18, SCREEN_H - 34, 2, white, SCREEN_W - 36);
            } else {
                drawText(renderer, "[D-Pad]Img [L/R]TopMenu [A]Use/1:1 [Y]Auto [-]NR [X]Del [ZL+X]Undo",
                         18, SCREEN_H - 34, 2, muted, SCREEN_W - 36);
            }
        }

        // Live Google Drive batch upload progress banner
        if (upStat.active && upStat.totalCount > 0) {
            SDL_Rect ubox = {SCREEN_W - 430, HEADER_H + TOOLBAR_H + 10, 412, 58};
            SDL_SetRenderDrawColor(renderer, 18, 28, 48, 235);
            SDL_RenderFillRect(renderer, &ubox);
            drawThickRect(renderer, ubox, 2, accent);

            char uline[96];
            std::snprintf(uline, sizeof(uline), "GDrive %d/%d: %s",
                          upStat.doneCount + 1, upStat.totalCount, upStat.currentName.c_str());
            drawText(renderer, uline, ubox.x + 12, ubox.y + 8, 2, white, ubox.w - 24);

            SDL_Rect trk = {ubox.x + 12, ubox.y + 36, ubox.w - 24, 12};
            SDL_SetRenderDrawColor(renderer, 36, 48, 72, 255);
            SDL_RenderFillRect(renderer, &trk);
            float p = static_cast<float>(upStat.doneCount) / static_cast<float>(upStat.totalCount);
            SDL_Rect fil = {trk.x, trk.y, static_cast<int>(trk.w * p), trk.h};
            SDL_SetRenderDrawColor(renderer, emerald.r, emerald.g, emerald.b, 255);
            SDL_RenderFillRect(renderer, &fil);
        }

        // Settings Modal (Configure Google Drive URL + Gemini API Key)
        if (showSettingsModal) {
            SDL_Rect dim = {0, 0, SCREEN_W, SCREEN_H};
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 185);
            SDL_RenderFillRect(renderer, &dim);

            SDL_Rect box = {150, 120, 980, 460};
            SDL_SetRenderDrawColor(renderer, 22, 30, 48, 255);
            SDL_RenderFillRect(renderer, &box);
            drawThickRect(renderer, box, 2, accent);

            drawText(renderer, "Settings - Photo Up", 190, 146, 3, white);

            drawText(renderer, "1. Google Drive Upload URL:", 190, 206, 2, muted);
            SDL_Rect urlBox = {190, 234, 900, 48};
            SDL_SetRenderDrawColor(renderer, 12, 18, 30, 255);
            SDL_RenderFillRect(renderer, &urlBox);
            drawThickRect(renderer, urlBox, 1, {71, 85, 105, 255});
            std::string shownUrl = settings.gdriveUrl.empty() ? "(Not configured - press A to enter URL)" : settings.gdriveUrl;
            drawText(renderer, shownUrl, urlBox.x + 14, urlBox.y + 16, 2,
                     settings.gdriveUrl.empty() ? amber : emerald, urlBox.w - 28);

            drawText(renderer, "2. Gemini API Key (AI Object/Person Removal):", 190, 306, 2, muted);
            SDL_Rect keyBox = {190, 334, 900, 48};
            SDL_SetRenderDrawColor(renderer, 12, 18, 30, 255);
            SDL_RenderFillRect(renderer, &keyBox);
            drawThickRect(renderer, keyBox, 1, {71, 85, 105, 255});
            drawText(renderer, maskApiKey(settings.geminiApiKey), keyBox.x + 14, keyBox.y + 16, 2,
                     settings.geminiApiKey.empty() ? amber : rose, keyBox.w - 28);

            drawText(renderer, "Tip: Edit sdmc:/switch/PhotoUp/settings.ini", 190, 412, 2, muted, 900);

            SDL_Rect bEditUrl = {190, 496, 290, 48};
            SDL_SetRenderDrawColor(renderer, 37, 99, 235, 255);
            SDL_RenderFillRect(renderer, &bEditUrl);
            drawText(renderer, "[A] Drive URL", bEditUrl.x + 36, bEditUrl.y + 16, 2, white, bEditUrl.w - 20);

            SDL_Rect bEditKey = {500, 496, 330, 48};
            SDL_SetRenderDrawColor(renderer, 225, 29, 72, 255);
            SDL_RenderFillRect(renderer, &bEditKey);
            drawText(renderer, "[X] Gemini API Key", bEditKey.x + 18, bEditKey.y + 16, 2, white, bEditKey.w - 20);

            SDL_Rect bClose = {850, 496, 230, 48};
            SDL_SetRenderDrawColor(renderer, 51, 65, 85, 255);
            SDL_RenderFillRect(renderer, &bClose);
            drawText(renderer, "[B] Close", bClose.x + 42, bClose.y + 16, 2, white);
        }

        if (!toastMsg.empty() && now < toastUntil) {
            SDL_Rect toast = {SCREEN_W / 2 - 370, HEADER_H + TOOLBAR_H + 10, 740, 42};
            SDL_SetRenderDrawColor(renderer, toastError ? 185 : 5, toastError ? 28 : 150, toastError ? 28 : 105, 235);
            SDL_RenderFillRect(renderer, &toast);
            drawText(renderer, toastMsg, toast.x + 18, toast.y + 13, 2, white, toast.w - 36);
        }

        SDL_RenderPresent(renderer);
    }

cleanup:
    for (const auto& rec : undoStack) {
        std::remove(rec.trashPath.c_str());
    }
    undoStack.clear();
    updateCpuBoost(false);
    loader.cancelAll();
    clearEditedPreview();
    clearFullTex();
    thumbCache.clear();
    previewCache.clear();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    IMG_Quit();
    uploader.cancelAndJoin();
    SDL_Quit();
    curl_global_cleanup();
    if (g_usbReady) usbHsFsExit();
    socketExit();
    return 0;
}
