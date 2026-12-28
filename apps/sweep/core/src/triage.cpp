#include "hb/disk/triage.hpp"

#include <cstdio>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <wintrust.h>
#  include <softpub.h>
#  include <mscat.h>
#  include <wincrypt.h>
#endif

namespace hb::disk {

const char* signature_status_name(SignatureStatus s) {
    switch (s) {
        case SignatureStatus::SignedValid: return "Signed (Valid)";
        case SignatureStatus::SignedUntrusted: return "Signed (Untrusted)";
        case SignatureStatus::Unsigned: return "Unsigned";
        case SignatureStatus::Error: return "Check Error";
        case SignatureStatus::Unknown:
        default: return "Unknown";
    }
}

#ifdef _WIN32
namespace {

std::string wide_to_utf8(const wchar_t* wstr) {
    if (wstr == nullptr || *wstr == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

std::string extract_signer_from_file(const std::wstring& path_w) {
    HCERTSTORE hStore = nullptr;
    HCRYPTMSG hMsg = nullptr;
    DWORD encoding = 0;
    DWORD content_type = 0;
    DWORD format_type = 0;

    if (!CryptQueryObject(
            CERT_QUERY_OBJECT_FILE,
            path_w.c_str(),
            CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
            CERT_QUERY_FORMAT_FLAG_BINARY,
            0,
            &encoding,
            &content_type,
            &format_type,
            &hStore,
            &hMsg,
            nullptr)) {
        return {};
    }

    std::string signer;
    DWORD si_size = 0;
    if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &si_size) && si_size > 0) {
        std::vector<BYTE> buf(si_size);
        if (CryptMsgGetParam(hMsg, CMSG_SIGNER_INFO_PARAM, 0, buf.data(), &si_size)) {
            auto* si = reinterpret_cast<PCMSG_SIGNER_INFO>(buf.data());
            CERT_INFO ci{};
            ci.Issuer = si->Issuer;
            ci.SerialNumber = si->SerialNumber;
            PCCERT_CONTEXT pCert = CertFindCertificateInStore(
                hStore,
                X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                0,
                CERT_FIND_SUBJECT_CERT,
                &ci,
                nullptr);
            if (pCert != nullptr) {
                wchar_t name_buf[256]{};
                if (CertGetNameStringW(pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name_buf, 256) > 1) {
                    signer = wide_to_utf8(name_buf);
                }
                CertFreeCertificateContext(pCert);
            }
        }
    }

    if (hStore != nullptr) CertCloseStore(hStore, 0);
    if (hMsg != nullptr) CryptMsgClose(hMsg);
    return signer;
}

std::string hex_status(LONG status) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(status));
    return std::string(buf);
}

SignatureInfo verify_catalog_offline(const std::wstring& path_w) {
    SignatureInfo info{};
    info.status = SignatureStatus::Unsigned;

    HANDLE hFile = CreateFileW(path_w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        info.status = SignatureStatus::Error;
        info.detail = "Unable to open file for catalog check.";
        return info;
    }

    HCATADMIN hCatAdmin = nullptr;
    if (!CryptCATAdminAcquireContext(&hCatAdmin, nullptr, 0)) {
        CloseHandle(hFile);
        return info;
    }

    DWORD hash_len = 0;
    CryptCATAdminCalcHashFromFileHandle(hFile, &hash_len, nullptr, 0);
    if (hash_len == 0) {
        CryptCATAdminReleaseContext(hCatAdmin, 0);
        CloseHandle(hFile);
        return info;
    }

    std::vector<BYTE> hash(hash_len);
    if (!CryptCATAdminCalcHashFromFileHandle(hFile, &hash_len, hash.data(), 0)) {
        CryptCATAdminReleaseContext(hCatAdmin, 0);
        CloseHandle(hFile);
        return info;
    }

    HCATINFO hCatInfo = CryptCATAdminEnumCatalogFromHash(hCatAdmin, hash.data(), hash_len, 0, nullptr);
    if (hCatInfo != nullptr) {
        CATALOG_INFO cat_info{};
        cat_info.cbStruct = sizeof(cat_info);
        if (CryptCATCatalogInfoFromContext(hCatInfo, &cat_info, 0)) {
            std::wstring member_tag(hash_len * 2, L'\0');
            for (DWORD i = 0; i < hash_len; ++i) {
                swprintf(member_tag.data() + i * 2, 3, L"%02X", hash[i]);
            }

            WINTRUST_CATALOG_INFO wci{};
            wci.cbStruct = sizeof(wci);
            wci.pcwszCatalogFilePath = cat_info.wszCatalogFile;
            wci.pcwszMemberFilePath = path_w.c_str();
            wci.pcwszMemberTag = member_tag.c_str();
            wci.hMemberFile = hFile;
            wci.pbCalculatedFileHash = hash.data();
            wci.cbCalculatedFileHash = hash_len;

            WINTRUST_DATA wtd{};
            wtd.cbStruct = sizeof(wtd);
            wtd.dwUIChoice = WTD_UI_NONE;
            wtd.fdwRevocationChecks = WTD_REVOKE_NONE;
            wtd.dwUnionChoice = WTD_CHOICE_CATALOG;
            wtd.pCatalog = &wci;
            wtd.dwStateAction = WTD_STATEACTION_VERIFY;
            wtd.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;

            GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
            const LONG res = WinVerifyTrust(nullptr, &action, &wtd);
            wtd.dwStateAction = WTD_STATEACTION_CLOSE;
            WinVerifyTrust(nullptr, &action, &wtd);

            if (res == ERROR_SUCCESS) {
                info.status = SignatureStatus::SignedValid;
                info.signer = extract_signer_from_file(cat_info.wszCatalogFile);
                if (info.signer.empty()) {
                    info.signer = "Catalog-Signed";
                }
                info.detail = "Verified offline via Windows catalog.";
            } else {
                info.status = SignatureStatus::SignedUntrusted;
                info.detail = "Catalog trust error " + hex_status(res);
            }
        }
        CryptCATAdminReleaseCatalogContext(hCatAdmin, hCatInfo, 0);
    }

    CryptCATAdminReleaseContext(hCatAdmin, 0);
    CloseHandle(hFile);
    return info;
}

} // namespace

SignatureInfo verify_authenticode_offline(const std::filesystem::path& path) {
    SignatureInfo info{};
    const std::wstring path_w = path.wstring();
    if (path_w.empty()) {
        info.status = SignatureStatus::Error;
        info.detail = "Empty path.";
        return info;
    }

    WINTRUST_FILE_INFO file_info{};
    file_info.cbStruct = sizeof(file_info);
    file_info.pcwszFilePath = path_w.c_str();

    WINTRUST_DATA wtd{};
    wtd.cbStruct = sizeof(wtd);
    wtd.dwUIChoice = WTD_UI_NONE;
    wtd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wtd.dwUnionChoice = WTD_CHOICE_FILE;
    wtd.pFile = &file_info;
    wtd.dwStateAction = WTD_STATEACTION_VERIFY;
    wtd.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;

    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG res = WinVerifyTrust(nullptr, &action, &wtd);
    wtd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &wtd);

    if (res == ERROR_SUCCESS) {
        info.status = SignatureStatus::SignedValid;
        info.signer = extract_signer_from_file(path_w);
        info.detail = "Embedded Authenticode signature verified offline.";
        return info;
    }
    if (res == TRUST_E_NOSIGNATURE) {
        // Windows system binaries (e.g. kernel32.dll) use catalog signatures rather than embedded ones.
        return verify_catalog_offline(path_w);
    }
    if (res == TRUST_E_SUBJECT_NOT_TRUSTED ||
        res == CERT_E_UNTRUSTEDROOT ||
        res == CERT_E_EXPIRED ||
        res == CERT_E_CHAINING ||
        res == TRUST_E_EXPLICIT_DISTRUST) {
        info.status = SignatureStatus::SignedUntrusted;
        info.signer = extract_signer_from_file(path_w);
        info.detail = "Signature failed offline trust check (" + hex_status(res) + ").";
        return info;
    }

    info.status = SignatureStatus::Unsigned;
    info.detail = "No valid signature (" + hex_status(res) + ").";
    return info;
}

#else

SignatureInfo verify_authenticode_offline(const std::filesystem::path& /*path*/) {
    SignatureInfo info{};
    info.status = SignatureStatus::Unknown;
    info.detail = "Authenticode verification is Windows-only.";
    return info;
}

#endif

} // namespace hb::disk
