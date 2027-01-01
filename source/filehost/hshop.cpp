#include <regex>
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>
#include <http/httplib.h>

#include "common.h"
#include "hshop.h"

HShopHost::HShopHost(const std::string &url) : FileHost(url)
{
    SetReferer(UrlOrigin(url));
}

bool HShopHost::IsValidUrl()
{
    std::regex regex(HSHOP_REGEX);

    if (std::regex_match(url, regex))
        return true;
    return false;
}

std::string HShopHost::GetDownloadUrl()
{
    std::regex re("https://hshop\\.erista\\.me");
    std::string path = std::regex_replace(url, re, "");

    httplib::Client tmp_client("https://hshop.erista.me");
    tmp_client.set_keep_alive(true);
    tmp_client.set_follow_location(true);
    tmp_client.set_connection_timeout(30);
    tmp_client.set_read_timeout(30);
    tmp_client.enable_server_certificate_verification(false);

    auto res = tmp_client.Get(path);
    if (res && HTTP_SUCCESS(res->status))
    {
        lxb_status_t status;
        lxb_dom_element_t *element;
        lxb_html_document_t *document;
        lxb_dom_collection_t *collection;
        const lxb_char_t *value;
        size_t value_len;

        document = lxb_html_document_create();
        status = lxb_html_document_parse(document, (lxb_char_t *)res->body.c_str(), res->body.length());
        if (status != LXB_STATUS_OK)
            return "";

        collection = lxb_dom_collection_make(&document->dom_document, 16);
        if (collection == NULL)
        {
            lxb_html_document_destroy(document);
            return "";
        }

        // The download link is the anchor under the "ddl-section" div.
        status = lxb_dom_elements_by_class_name(lxb_dom_interface_element(document->body),
                        collection, (const lxb_char_t *)"ddl-section", 11);
        if (status != LXB_STATUS_OK)
        {
            lxb_dom_collection_destroy(collection, true);
            lxb_html_document_destroy(document);
            return "";
        }

        // The page can carry more than one "ddl-section" div (hidden
        // variants); use the first anchor href found in any of them.
        std::string download_url;
        for (size_t i = 0; i < lxb_dom_collection_length(collection); i++)
        {
            element = lxb_dom_collection_element(collection, i);

            lxb_dom_collection_t *link_collection = lxb_dom_collection_make(&document->dom_document, 8);
            if (link_collection == NULL)
                continue;

            status = lxb_dom_elements_by_tag_name(element, link_collection,
                            (const lxb_char_t *)"a", 1);
            if (status == LXB_STATUS_OK)
            {
                for (size_t j = 0; j < lxb_dom_collection_length(link_collection); j++)
                {
                    lxb_dom_element_t *link = lxb_dom_collection_element(link_collection, j);
                    value = lxb_dom_element_get_attribute(link, (const lxb_char_t *)"href", 4, &value_len);
                    if (value != nullptr)
                    {
                        download_url = std::string((char *)value, value_len);
                        break;
                    }
                }
            }
            lxb_dom_collection_destroy(link_collection, true);

            if (!download_url.empty())
                break;
        }

        lxb_dom_collection_destroy(collection, true);
        lxb_html_document_destroy(document);

        return download_url;
    }

    return "";
}
