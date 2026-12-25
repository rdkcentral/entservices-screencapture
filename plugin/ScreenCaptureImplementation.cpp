/**
 * If not stated otherwise in this file or this component's LICENSE
 * file the following copyright and licenses apply:
 *
 * Copyright 2025 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 **/

#include "ScreenCaptureImplementation.h"

#include "UtilsJsonRpc.h"
#include "UtilsgetRFCConfig.h"

#include <png.h>
#include <curl/curl.h>
#include <algorithm>
#include <cctype>
#include <arpa/inet.h>
#include <netinet/in.h>

// IN6_IS_ADDR_UNIQUE_LOCAL is not defined on all platforms (non-POSIX extension).
// Provide a portable fallback: fc00::/7 means first byte is 0xFC or 0xFD.
#ifndef IN6_IS_ADDR_UNIQUE_LOCAL
#define IN6_IS_ADDR_UNIQUE_LOCAL(a) \
    ((((const uint8_t *)(a))[0] & 0xFE) == 0xFC)
#endif

// CURLU_NON_SUPPORT_SCHEME was added in libcurl 7.78.0.
// Fall back to 0 (no special flags) if not available.
#ifndef CURLU_NON_SUPPORT_SCHEME
#define CURLU_NON_SUPPORT_SCHEME 0
#endif

#ifdef USE_DRM_SCREENCAPTURE
#include "Implementation/drm/drmsc.h"
#endif

#define API_VERSION_NUMBER_MAJOR 1
#define API_VERSION_NUMBER_MINOR 0
#define API_VERSION_NUMBER_PATCH 0

#define VNC_SCREENSHOT_URL "http://127.0.0.1:5800/screenshot.png"

namespace WPEFramework
{
    namespace Plugin
    {

        SERVICE_REGISTRATION(ScreenCaptureImplementation, 1, 0);
        ScreenCaptureImplementation *ScreenCaptureImplementation::_instance = nullptr;

        ScreenCaptureImplementation::ScreenCaptureImplementation()
            : _adminLock(), mShell(nullptr)
        {
            LOGINFO("Create ScreenCaptureImplementation Instance");
            ScreenCaptureImplementation::_instance = this;
            screenShotDispatcher = new WPEFramework::Core::TimerType<ScreenShotJob>(64 * 1024, "ScreenCaptureDispatcher");
        }

        ScreenCaptureImplementation::~ScreenCaptureImplementation()
        {
            LOGINFO("Call ScreenCaptureImplementation destructor\n");

            ScreenCaptureImplementation::_instance = nullptr;
            mShell = nullptr;
            delete screenShotDispatcher;
        }

        /**
         * Register a notification callback
         */
        Core::hresult ScreenCaptureImplementation::Register(Exchange::IScreenCapture::INotification *notification)
        {
            ASSERT(nullptr != notification);

            _adminLock.Lock();

            // Make sure we can't register the same notification callback multiple times
            if (std::find(_screenCaptureNotification.begin(), _screenCaptureNotification.end(), notification) == _screenCaptureNotification.end())
            {
                _screenCaptureNotification.push_back(notification);
                notification->AddRef();
            }
            else
            {
                LOGERR("same notification is registered already");
            }

            _adminLock.Unlock();

            return Core::ERROR_NONE;
        }

        /**
         * Unregister a notification callback
         */
        Core::hresult ScreenCaptureImplementation::Unregister(Exchange::IScreenCapture::INotification *notification)
        {
            Core::hresult status = Core::ERROR_GENERAL;

            ASSERT(nullptr != notification);

            _adminLock.Lock();

            // we just unregister one notification once
            auto itr = std::find(_screenCaptureNotification.begin(), _screenCaptureNotification.end(), notification);
            if (itr != _screenCaptureNotification.end())
            {
                (*itr)->Release();
                LOGINFO("Unregister notification");
                _screenCaptureNotification.erase(itr);
                status = Core::ERROR_NONE;
            }
            else
            {
                LOGERR("notification not found");
            }

            _adminLock.Unlock();

            return status;
        }

        uint32_t ScreenCaptureImplementation::Configure(PluginHost::IShell *shell)
        {
            LOGINFO("Configuring ScreenCaptureImplementation");
            uint32_t result = Core::ERROR_NONE;
            ASSERT(shell != nullptr);
            mShell = shell;
            mShell->AddRef();

            return result;
        }

        void ScreenCaptureImplementation::dispatchEvent(Event event, const JsonObject &params)
        {
            Core::IWorkerPool::Instance().Submit(Job::Create(this, event, params));
        }

        void ScreenCaptureImplementation::Dispatch(Event event, const JsonObject params)
        {
            _adminLock.Lock();

            std::list<Exchange::IScreenCapture::INotification *>::const_iterator index(_screenCaptureNotification.begin());

            switch (event)
            {
            case SCREENCAPTURE_EVENT_UPLOADCOMPLETE:
                while (index != _screenCaptureNotification.end())
                {
                    bool status = params["status"].Boolean();
                    string message = params["message"].String();
                    string call_guid = params["call_guid"].String();
                    (*index)->UploadComplete(status, message, call_guid);
                    ++index;
                }
                break;

            default:
                LOGWARN("Event[%u] not handled", event);
                break;
            }
            _adminLock.Unlock();
        }

        Core::hresult ScreenCaptureImplementation::SendScreenshot(const string &callGUID, Result &result)
        {
            return StartScreenCapture(callGUID, result, HTTP_UPLOAD_REQUEST_POST);
        }

        Core::hresult ScreenCaptureImplementation::PutScreenshot(const string &callGUID, Result &result)
        {
            return StartScreenCapture(callGUID, result, HTTP_UPLOAD_REQUEST_PUT);
        }

        Core::hresult ScreenCaptureImplementation::StartScreenCapture(const string &callGUID, Result &result, HTTPRequestType httpRequestType)
        {
            static const char* kEnableKey = "Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ScreenCapture.Enable";
            static const char* kUrlKey = "Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ScreenCapture.URL";

            RFC_ParamData_t enableStr = {0};
            RFC_ParamData_t urlStr = {0};
            
            std::lock_guard<std::mutex> guard(m_callMutex);
            
            if (callGUID.empty()) {
                LOGERR("callGUID is empty");
                result.success = false;
                return Core::ERROR_GENERAL;
            }
                        
            bool enableSet = Utils::getRFCConfig(kEnableKey, enableStr);
            if (!enableSet)
            {
                LOGERR("Failed to get RFC '%s'", kEnableKey);
                result.success = false;
                return Core::ERROR_GENERAL;
            }

            // Interpret boolean value case-insensitively
            std::string enableNorm = enableStr.value;
            for (char& c : enableNorm) {
                c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
            }
            bool isEnabled = (enableNorm == "true");

            if (!isEnabled)
            {
                LOGERR("ScreenCapture is disabled by RFC '%s'", kEnableKey);
                result.success = false;
                return Core::ERROR_GENERAL;
            }

            // Get URL
            bool urlSet = Utils::getRFCConfig(kUrlKey, urlStr);
            if (!urlSet)
            {
                LOGERR("Failed to get RFC '%s'", kUrlKey);
                result.success = false;
                return Core::ERROR_GENERAL;
            }

            std::string url = urlStr.value;
            LOGINFO();
            if (url.empty())
            {
                LOGERR("RFC '%s' is empty", kUrlKey);
                result.success = false;
                return Core::ERROR_GENERAL;
            }

            // Validate URL before accepting it
            if (!isValidUploadUrl(url))
            {
                LOGERR("RFC URL validation failed for '%s'", kUrlKey);
                result.success = false;
                return Core::ERROR_GENERAL;
            }

            this->url = std::move(url);
            this->callGUID = callGUID;
            this->httpRequestType = httpRequestType;
                        
            screenShotDispatcher->Schedule(Core::Time::Now().Add(0), ScreenShotJob(this));

            result.success = true;
            return Core::ERROR_NONE;
        }

        /* static */ bool ScreenCaptureImplementation::validateUrlSafety(const std::string &url)
        {
            if (url.empty())
            {
                return false;
            }

            // Use libcurl's URL parser for robust validation
            CURLU *h = curl_url();
            if (!h)
            {
                LOGERR("Failed to create CURL URL handle");
                return false;
            }

            CURLUcode rc = curl_url_set(h, CURLUPART_URL, url.c_str(), CURLU_NON_SUPPORT_SCHEME);
            if (rc != CURLUE_OK)
            {
                // curl_url_strerror() requires libcurl >= 7.80.0
#if CURL_AT_LEAST_VERSION(7, 80, 0)
                LOGERR("Invalid URL format: %s", curl_url_strerror(rc));
#else
                LOGERR("Invalid URL format (error code %d)", static_cast<int>(rc));
#endif
                curl_url_cleanup(h);
                return false;
            }

            // Extract and validate scheme
            char *scheme = nullptr;
            rc = curl_url_get(h, CURLUPART_SCHEME, &scheme, 0);
            if (rc != CURLUE_OK || !scheme)
            {
                LOGERR("Failed to extract URL scheme");
                curl_url_cleanup(h);
                return false;
            }

            std::string schemeStr(scheme);
            curl_free(scheme);

            // Allow only http and https schemes
            if (schemeStr != "http" && schemeStr != "https")
            {
                LOGERR("Invalid URL scheme: only http and https are allowed");
                curl_url_cleanup(h);
                return false;
            }

            // Reject userinfo (username:password@host) to prevent bypasses
            char *user = nullptr;
            char *password = nullptr;
            rc = curl_url_get(h, CURLUPART_USER, &user, 0);
            bool hasUser = (rc == CURLUE_OK && user);
            if (hasUser)
            {
                curl_free(user);
            }

            rc = curl_url_get(h, CURLUPART_PASSWORD, &password, 0);
            bool hasPassword = (rc == CURLUE_OK && password);
            if (hasPassword)
            {
                curl_free(password);
            }

            if (hasUser || hasPassword)
            {
                LOGERR("URL contains userinfo: not allowed");
                curl_url_cleanup(h);
                return false;
            }

            // Extract hostname for validation
            char *host = nullptr;
            rc = curl_url_get(h, CURLUPART_HOST, &host, 0);
            if (rc != CURLUE_OK || !host)
            {
                LOGERR("Failed to extract URL host");
                curl_url_cleanup(h);
                return false;
            }

            std::string hostStr(host);
            curl_free(host);

            // Strip IPv6 brackets: curl_url_get returns "[::1]" for IPv6 hosts
            if (hostStr.size() >= 2 && hostStr.front() == '[' && hostStr.back() == ']')
            {
                hostStr = hostStr.substr(1, hostStr.size() - 2);
            }

            // Convert to lowercase for comparison
            for (char& c : hostStr) {
                c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
            }

            // Reject IPv6 zone identifiers (e.g., fe80::1%25lo)
            if (hostStr.find('%') != std::string::npos)
            {
                LOGERR("URL contains IPv6 zone identifier: not allowed");
                curl_url_cleanup(h);
                return false;
            }

            // Reject localhost variants
            if (hostStr == "localhost" || hostStr == "localhost.")
            {
                LOGERR("URL targets localhost: not allowed");
                curl_url_cleanup(h);
                return false;
            }

            // Strip trailing dot from IP literals to prevent bypass
            if (!hostStr.empty() && hostStr.back() == '.')
            {
                hostStr.pop_back();
            }

            // Parse and validate IP addresses
            struct in_addr addr;
            struct in6_addr addr6;

            // Check IPv4
            if (inet_pton(AF_INET, hostStr.c_str(), &addr) == 1)
            {
                uint32_t ip = ntohl(addr.s_addr);

                // Reject unspecified (0.0.0.0/8)
                if ((ip & 0xFF000000) == 0x00000000)
                {
                    LOGERR("URL targets unspecified address: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject loopback (127.0.0.0/8)
                if ((ip & 0xFF000000) == 0x7F000000)
                {
                    LOGERR("URL targets loopback address: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject private ranges (10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16)
                if ((ip & 0xFF000000) == 0x0A000000 ||  // 10.0.0.0/8
                    (ip & 0xFFF00000) == 0xAC100000 ||  // 172.16.0.0/12
                    (ip & 0xFFFF0000) == 0xC0A80000)    // 192.168.0.0/16
                {
                    LOGERR("URL targets private network: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject link-local (169.254.0.0/16)
                if ((ip & 0xFFFF0000) == 0xA9FE0000)
                {
                    LOGERR("URL targets link-local address: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject carrier-grade NAT (100.64.0.0/10)
                if ((ip & 0xFFC00000) == 0x64400000)
                {
                    LOGERR("URL targets carrier-grade NAT: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }
            }
            // Check IPv6
            else if (inet_pton(AF_INET6, hostStr.c_str(), &addr6) == 1)
            {
                // Reject unspecified (::)
                if (IN6_IS_ADDR_UNSPECIFIED(&addr6))
                {
                    LOGERR("URL targets IPv6 unspecified: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject loopback (::1)
                if (IN6_IS_ADDR_LOOPBACK(&addr6))
                {
                    LOGERR("URL targets IPv6 loopback: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject link-local (fe80::/10)
                if (IN6_IS_ADDR_LINKLOCAL(&addr6))
                {
                    LOGERR("URL targets IPv6 link-local: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject unique-local (fc00::/7, fd00::/8)
                if (IN6_IS_ADDR_UNIQUE_LOCAL(&addr6))
                {
                    LOGERR("URL targets IPv6 unique-local: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Reject IPv4-mapped IPv6 (::ffff:0:0/96)
                if (IN6_IS_ADDR_V4MAPPED(&addr6))
                {
                    LOGERR("URL targets IPv4-mapped IPv6: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }
            }
            else
            {
                // Hostname path: reject numeric-looking hostnames that aren't canonical IP literals
                // Reject hostnames that look like alternate IP encodings:
                //  - Pure decimal: 2130706433 (= 127.0.0.1)
                //  - Hex: 0x7f000001
                //  - Octal-style dotted: 0177.0.0.1
                //  - Mixed dotted-numeric: 127.1 (some resolvers expand this)

                // Check 1: Reject pure decimal (all digits, no dots)
                bool allDigits = !hostStr.empty();
                for (char c : hostStr)
                {
                    if (!std::isdigit(static_cast<unsigned char>(c)))
                    {
                        allDigits = false;
                        break;
                    }
                }
                if (allDigits)
                {
                    LOGERR("URL contains numeric decimal hostname: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Check 2: Reject hex IP (starts with 0x/0X)
                if (hostStr.size() > 2 && hostStr[0] == '0' && (hostStr[1] == 'x' || hostStr[1] == 'X'))
                {
                    LOGERR("URL contains hex IP hostname: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }

                // Check 3: Reject dotted-numeric (only digits and dots, e.g. 0177.0.0.1 or 127.1)
                bool dottedNumeric = !hostStr.empty();
                for (char c : hostStr)
                {
                    if (!std::isdigit(static_cast<unsigned char>(c)) && c != '.')
                    {
                        dottedNumeric = false;
                        break;
                    }
                }
                if (dottedNumeric)
                {
                    LOGERR("URL contains dotted-numeric hostname: not allowed");
                    curl_url_cleanup(h);
                    return false;
                }
            }
            // For hostnames, we cannot reliably prevent DNS rebinding without resolution
            // This is a known limitation. The fix prevents direct IP-based SSRF.

            curl_url_cleanup(h);
            return true;
        }

        /* static */ bool ScreenCaptureImplementation::validateAllowedUploadUrl(const std::string &url, const std::string &configuredUrl)
        {
            if (!validateUrlSafety(url) || !validateUrlSafety(configuredUrl))
                return false;

            auto getPart = [](const std::string& value, CURLUPart part, std::string& output) {
                CURLU* handle = curl_url();
                if (!handle || curl_url_set(handle, CURLUPART_URL, value.c_str(), 0) != CURLUE_OK)
                {
                    if (handle)
                        curl_url_cleanup(handle);
                    return false;
                }
                char* raw = nullptr;
                const CURLUcode rc = curl_url_get(handle, part, &raw, 0);
                if (rc == CURLUE_OK && raw)
                {
                    output.assign(raw);
                    curl_free(raw);
                }
                curl_url_cleanup(handle);
                return rc == CURLUE_OK && !output.empty();
            };

            std::string scheme;
            std::string host;
            std::string configuredScheme;
            std::string configuredHost;
            if (!getPart(url, CURLUPART_SCHEME, scheme) || !getPart(url, CURLUPART_HOST, host)
                || !getPart(configuredUrl, CURLUPART_SCHEME, configuredScheme)
                || !getPart(configuredUrl, CURLUPART_HOST, configuredHost))
                return false;
            std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            std::transform(configuredHost.begin(), configuredHost.end(), configuredHost.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return scheme == "https" && configuredScheme == "https" && host == configuredHost;
        }

        bool ScreenCaptureImplementation::isValidUploadUrl(const std::string &url) const
        {
#if defined(RDK_SERVICES_L1_TEST) || defined(RDK_SERVICE_L2_TEST)
            // In unit tests, skip SSRF validation for integration tests
            // that connect to loopback test servers. The validation logic
            // itself is tested via validateUrlSafety() directly.
            (void)url;
            return !url.empty();
#else
            static const char* kUrlKey = "Device.DeviceInfo.X_RDKCENTRAL-COM_RFC.Feature.ScreenCapture.URL";
            RFC_ParamData_t configuredUrl = {0};
            return Utils::getRFCConfig(kUrlKey, configuredUrl)
                && validateAllowedUploadUrl(url, configuredUrl.value);
#endif
        }

        Core::hresult ScreenCaptureImplementation::UploadScreenCapture(const string &url, const string &callGUID, Result &result)
        {

            std::lock_guard<std::mutex> guard(m_callMutex);

            LOGINFO();

            if (url.empty())
            {
                LOGERR("Upload url is not specified");
                return Core::ERROR_GENERAL;
            }

            // Validate URL before accepting it
            if (!isValidUploadUrl(url))
            {
                LOGERR("Upload URL validation failed");
                result.success = false;
                return Core::ERROR_GENERAL;
            }

            this->url = url;
            this->httpRequestType = HTTP_UPLOAD_REQUEST_POST;
            
            if (!callGUID.empty())
            {
                this->callGUID = callGUID;
            }
            screenShotDispatcher->Schedule(Core::Time::Now().Add(0), ScreenShotJob(this));

            result.success = true;
            return Core::ERROR_NONE;
        }

        static void PngWriteCallback(png_structp png_ptr, png_bytep data, png_size_t length)
        {
            std::vector<unsigned char> *p = (std::vector<unsigned char> *)png_get_io_ptr(png_ptr);
            p->insert(p->end(), data, data + length);
        }

        static bool saveToPng(unsigned char *data, int width, int height, std::vector<unsigned char> &png_out_data)
        {
            int bitdepth = 8;
            int colortype = PNG_COLOR_TYPE_RGBA;
            int pitch = 4 * width;
            int transform = PNG_TRANSFORM_IDENTITY;

            int i = 0;
            int r = 0;
            png_structp png_ptr = NULL;
            png_infop info_ptr = NULL;
            png_bytep *row_pointers = NULL;

            if (NULL == data)
            {
                LOGERR("Error: failed to save the png because the given data is NULL.");
                r = -1;
                goto error;
            }

            if (0 == pitch)
            {
                LOGERR("Error: failed to save the png because the given pitch is 0.");
                r = -3;
                goto error;
            }

            png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
            if (NULL == png_ptr)
            {
                LOGERR("Error: failed to create the png write struct.");
                r = -5;
                goto error;
            }

            info_ptr = png_create_info_struct(png_ptr);
            if (NULL == info_ptr)
            {
                LOGERR("Error: failed to create the png info struct.");
                r = -6;
                goto error;
            }

            png_set_IHDR(png_ptr,
                         info_ptr,
                         width,
                         height,
                         bitdepth,           /* e.g. 8 */
                         colortype,          /* PNG_COLOR_TYPE_{GRAY, PALETTE, RGB, RGB_ALPHA, GRAY_ALPHA, RGBA, GA} */
                         PNG_INTERLACE_NONE, /* PNG_INTERLACE_{NONE, ADAM7 } */
                         PNG_COMPRESSION_TYPE_BASE,
                         PNG_FILTER_TYPE_BASE);

            row_pointers = (png_bytep *)malloc(sizeof(png_bytep) * height);

            for (i = 0; i < height; ++i)
                row_pointers[i] = data + i * pitch;

            png_set_write_fn(png_ptr, &png_out_data, PngWriteCallback, NULL);
            png_set_rows(png_ptr, info_ptr, row_pointers);
            png_write_png(png_ptr, info_ptr, transform, NULL);

        error:

            if (NULL != png_ptr)
            {

                if (NULL == info_ptr)
                {
                    LOGERR("Error: info ptr is null. not supposed to happen here.\n");
                }

                png_destroy_write_struct(&png_ptr, &info_ptr);
                png_ptr = NULL;
                info_ptr = NULL;
            }

            if (NULL != row_pointers)
            {
                free(row_pointers);
                row_pointers = NULL;
            }

            return (r == 0);
        }

        static size_t curlWriteCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
        {
            std::vector<unsigned char> *response = static_cast<std::vector<unsigned char> *>(userdata);
            size_t totalSize = size * nmemb;
            response->insert(response->end(), ptr, ptr + totalSize);
            return totalSize;
        }

        static bool getScreenContentVNC(std::vector<unsigned char> &png_out_data)
        {
            CURL *curlHandle = curl_easy_init();
            if (!curlHandle)
            {
                LOGERR("could not init curl");
                return false;
            }

            png_out_data.clear();

            CURLcode res;

            if ((res = curl_easy_setopt(curlHandle, CURLOPT_URL, VNC_SCREENSHOT_URL)) != CURLE_OK ||
                (res = curl_easy_setopt(curlHandle, CURLOPT_HTTPGET, 1L)) != CURLE_OK ||
                (res = curl_easy_setopt(curlHandle, CURLOPT_FAILONERROR, 1L)) != CURLE_OK ||
                (res = curl_easy_setopt(curlHandle, CURLOPT_WRITEFUNCTION, curlWriteCallback)) != CURLE_OK ||
                (res = curl_easy_setopt(curlHandle, CURLOPT_WRITEDATA, &png_out_data)) != CURLE_OK ||
                (res = curl_easy_setopt(curlHandle, CURLOPT_TIMEOUT, 5L)) != CURLE_OK)
            {
                LOGERR("Failed to set curl options: %s", curl_easy_strerror(res));
                curl_easy_cleanup(curlHandle);
                return false;
            }

            res = curl_easy_perform(curlHandle);

            long http_code = 0;
            curl_easy_getinfo(curlHandle, CURLINFO_RESPONSE_CODE, &http_code);

            if (res != CURLE_OK || http_code != 200)
            {
                LOGERR("Failed to get screen content from VNC, http code: %ld, error: %s", http_code, curl_easy_strerror(res));
                curl_easy_cleanup(curlHandle);
                return false;
            }

            curl_easy_cleanup(curlHandle);

            LOGINFO("Got %zu bytes of data from VNC endpoint", png_out_data.size());

            if (png_out_data.size() < 8 || png_sig_cmp(png_out_data.data(), 0, 8) != 0)
            {
                LOGERR("Data received from VNC is not a valid PNG");
                return false;
            }

            return true;
        }

#ifdef USE_DRM_SCREENCAPTURE
        static bool getScreenContent(std::vector<unsigned char> &png_out_data)
        {
            bool ret = true;
            uint8_t *buffer = nullptr;
            DRMScreenCapture *handle = nullptr;
            uint32_t size;
            do
            {
                handle = DRMScreenCapture_Init();
                if (handle == nullptr)
                {
                    LOGERR("[SCREENCAP] fail to DRMScreenCapture_Init ");
                    ret = false;
                    break;
                }

                // get screen size
                ret = DRMScreenCapture_GetScreenInfo(handle);
                if (!ret)
                {
                    LOGERR("[SCREENCAP] fail to DRMScreenCapture_GetScreenInfo ");
                    break;
                }

                // allocate buffer
                size = handle->pitch * handle->height;
                buffer = (uint8_t *)malloc(size);
                if (!buffer)
                {
                    LOGERR("[SCREENCAP] out of memory, fail to allocate buffer size=%d", size);
                    ret = false;
                    break;
                }

                ret = DRMScreenCapture_ScreenCapture(handle, buffer, size);
                if (!ret)
                {
                    LOGERR("[SCREENCAP] fail to DRMScreenCapture_ScreenCapture ");
                    break;
                }

                // process the rgb buffer
                for (unsigned int n = 0; n < handle->height; n++)
                {
                    for (unsigned int i = 0; i < handle->width; i++)
                    {
                        unsigned char *color = buffer + n * handle->pitch + i * 4;
                        unsigned char blue = color[0];
                        color[0] = color[2];
                        color[2] = blue;
                    }
                }
                if (!saveToPng(buffer, handle->width, handle->height, png_out_data))
                {
                    LOGERR("[SCREENCAP] could not convert screenshot to png");
                    ret = false;
                    break;
                }

                LOGINFO("[SCREENCAP] done");
            } while (false);

            // Finish and clean up
            if (buffer)
            {
                free(buffer);
            }
            if (handle)
            {
                ret = DRMScreenCapture_Destroy(handle);
                if (!ret)
                    LOGERR("[SCREENCAP] fail to DRMScreenCapture_Destroy ");
            }

            return ret;
        }
#endif

        uint64_t ScreenShotJob::Timed(const uint64_t scheduledTime)
        {
            if (!m_screenCapture)
            {
                LOGERR("!m_screenCapture");
                return 0;
            }

            std::vector<unsigned char> png_data;
            bool got_screenshot = false;

            got_screenshot = getScreenContentVNC(png_data);
            if (!got_screenshot)
            {
#ifdef USE_DRM_SCREENCAPTURE                
                LOGWARN("Calling drm getter");
                got_screenshot = getScreenContent(png_data);
#endif                
            }

            m_screenCapture->doUploadScreenCapture(png_data, got_screenshot);

            return 0;
        }

        bool ScreenCaptureImplementation::doUploadScreenCapture(const std::vector<unsigned char> &png_data, bool got_screenshot)
        {
            if (got_screenshot)
            {
                std::string error_str;
                std::string local_url;
                std::string local_callGUID;
                HTTPRequestType localHttpRequestType;

                {
                    std::lock_guard<std::mutex> guard(m_callMutex);
                    local_url = url;
                    local_callGUID = callGUID;
                    localHttpRequestType = httpRequestType;
                }

                LOGWARN("uploading %u of png data to '%s'", (uint32_t)png_data.size(), local_url.c_str());

                if (uploadDataToUrl(png_data, local_url.c_str(), localHttpRequestType, error_str))
                {
                    JsonObject params;
                    params["status"] = true;
                    params["message"] = "Success";
                    params["call_guid"] = local_callGUID.c_str();

                    dispatchEvent(SCREENCAPTURE_EVENT_UPLOADCOMPLETE, params);

                    return true;
                }
                else
                {
                    JsonObject params;
                    params["status"] = false;
                    params["message"] = std::string("Upload Failed: ") + error_str;
                    params["call_guid"] = local_callGUID.c_str();

                    dispatchEvent(SCREENCAPTURE_EVENT_UPLOADCOMPLETE, params);

                    return false;
                }
            }
            else
            {
                LOGERR("Error: could not get the screenshot");
                std::string local_callGUID;
                {
                    std::lock_guard<std::mutex> guard(m_callMutex);
                    local_callGUID = callGUID;
                }

                JsonObject params;
                params["status"] = false;
                params["message"] = "Failed to get screen data";
                params["call_guid"] = local_callGUID.c_str();

                dispatchEvent(SCREENCAPTURE_EVENT_UPLOADCOMPLETE, params);

                return false;
            }
        }

        bool ScreenCaptureImplementation::uploadDataToUrl(const std::vector<unsigned char> &data, const char *url, HTTPRequestType httpRequestType, std::string &error_str)
        {
            CURL *curl;
            CURLcode res;
            bool call_succeeded = true;

            if (!url || !strlen(url))
            {
                LOGERR("no url given");
                return false;
            }

            LOGWARN("uploading png data of size %u to '%s'", (uint32_t)data.size(), url);

            // init curl
            curl = curl_easy_init();

            if (!curl)
            {
                LOGERR("could not init curl\n");
                return false;
            }

            // create header
            struct curl_slist *chunk = NULL;
            chunk = curl_slist_append(chunk, "Content-Type: image/png");

            // set url and data
            res = curl_easy_setopt(curl, CURLOPT_URL, url);
            if (res != CURLE_OK)
            {
                LOGERR("CURLOPT_URL failed URL with error code: %s\n", curl_easy_strerror(res));
            }

            if (httpRequestType == HTTP_UPLOAD_REQUEST_PUT)
            {
                res = curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
                if (res != CURLE_OK)
                {
                    LOGERR("Failed to set CURLOPT_CUSTOMREQUEST with error code  %s\n", curl_easy_strerror(res));
                }
            }

            res = curl_easy_setopt(curl, CURLOPT_HTTPHEADER, chunk);
            if (res != CURLE_OK)
            {
                LOGERR("Failed to set CURLOPT_HTTPHEADER with error code  %s\n", curl_easy_strerror(res));
            }
            res = curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, data.size());
            if (res != CURLE_OK)
            {
                LOGERR("Failed to set CURLOPT_POSTFIELDSIZE with error code  %s\n", curl_easy_strerror(res));
            }
            res = curl_easy_setopt(curl, CURLOPT_POSTFIELDS, &data[0]);
            if (res != CURLE_OK)
            {
                LOGERR("Failed to set CURLOPT_POSTFIELDS with code  %s\n", curl_easy_strerror(res));
            }

            // perform blocking upload call
            res = curl_easy_perform(curl);

            // output success / failure log
            if (CURLE_OK == res)
            {
                long response_code;

                curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);

                if (600 > response_code && response_code >= 400)
                {
                    LOGERR("uploading failed with response code %ld\n", response_code);
                    error_str = std::string("response code:") + std::to_string(response_code);
                    call_succeeded = false;
                }
                else
                    LOGWARN("upload done");
            }
            else
            {
                LOGERR("upload failed with error %d:'%s'", res, curl_easy_strerror(res));
                error_str = std::to_string(res) + std::string(":'") + std::string(curl_easy_strerror(res)) + std::string("'");
                call_succeeded = false;
            }

            // clean up curl object
            curl_easy_cleanup(curl);
            curl_slist_free_all(chunk);

            return call_succeeded;
        }

    } // namespace Plugin
} // namespace WPEFramework
