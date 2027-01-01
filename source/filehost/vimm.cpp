#include <regex>
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>
#include <http/httplib.h>

#include "common.h"
#include "vimm.h"

static std::string QueryEscape(const std::string &value)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string escaped;

    for (std::string::const_iterator it = value.begin(); it != value.end(); ++it)
    {
        unsigned char c = (unsigned char)*it;
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            c == '-' || c == '.' || c == '_' || c == '~')
            escaped += (char)c;
        else
        {
            escaped += '%';
            escaped += hex[c >> 4];
            escaped += hex[c & 0x0F];
        }
    }

    return escaped;
}

// Returns the value of the selected option of the select with the given id,
// falling back to the value of the first option when nothing is selected.
static std::string GetSelectValue(lxb_html_document_t *document, const char *select_id)
{
    lxb_dom_collection_t *collection;
    lxb_dom_element_t *select_element = nullptr;
    lxb_dom_node_t *node;
    lxb_dom_element_t *option;
    const lxb_char_t *value;
    size_t value_len;
    std::string first_value;
    std::string result;

    collection = lxb_dom_collection_make(&document->dom_document, 16);
    if (collection == NULL)
        return "";

    if (lxb_dom_elements_by_tag_name(lxb_dom_interface_element(document->body), collection,
                                     (const lxb_char_t *)"select", 6) != LXB_STATUS_OK)
    {
        lxb_dom_collection_destroy(collection, true);
        return "";
    }

    for (size_t i = 0; i < lxb_dom_collection_length(collection); i++)
    {
        select_element = lxb_dom_collection_element(collection, i);
        if (select_element->attr_id != nullptr)
        {
            std::string id((char *)select_element->attr_id->value->data, select_element->attr_id->value->length);
            if (id == select_id)
                break;
        }
        select_element = nullptr;
    }

    if (select_element != nullptr)
    {
        bool have_first = false;
        for (node = NextChildElement(select_element); node != nullptr; node = NextElement(node))
        {
            option = lxb_dom_interface_element(node);
            value = lxb_dom_element_get_attribute(option, (const lxb_char_t *)"value", 5, &value_len);
            std::string option_value = (value != nullptr) ? std::string((char *)value, value_len) : std::string();
            if (!have_first)
            {
                first_value = option_value;
                have_first = true;
            }
            if (lxb_dom_element_has_attribute(option, (const lxb_char_t *)"selected", 8))
            {
                result = option_value;
                break;
            }
        }
        if (result.empty() && have_first)
            result = first_value;
    }

    lxb_dom_collection_destroy(collection, true);
    return result;
}

VimmHost::VimmHost(const std::string &url) : FileHost(url)
{
    SetReferer(url);
}

bool VimmHost::IsValidUrl()
{
    std::regex regex(VIMM_REGEX);

    if (std::regex_match(url, regex))
        return true;
    return false;
}

std::string VimmHost::GetDownloadUrl()
{
    std::regex re("https://vimm\\.net");
    std::string path = std::regex_replace(url, re, "");

    httplib::Client tmp_client("https://vimm.net");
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
        lxb_dom_element_t *dl_form = nullptr;
        lxb_dom_node_t *node;
        lxb_html_document_t *document;
        lxb_dom_collection_t *collection;
        const lxb_char_t *value;
        size_t value_len;

        document = lxb_html_document_create();
        status = lxb_html_document_parse(document, (lxb_char_t *)res->body.c_str(), res->body.length());
        if (status != LXB_STATUS_OK)
            return "";

        collection = lxb_dom_collection_make(&document->dom_document, 128);
        if (collection == NULL)
        {
            lxb_html_document_destroy(document);
            return "";
        }

        status = lxb_dom_elements_by_tag_name(lxb_dom_interface_element(document->body),
                        collection, (const lxb_char_t *)"form", 4);
        if (status != LXB_STATUS_OK)
        {
            lxb_dom_collection_destroy(collection, true);
            lxb_html_document_destroy(document);
            return "";
        }

        // The main download form is id="dl-form". Fallback: a form pointing at a
        // vimm download host that carries a token field (the key form has none).
        for (size_t i = 0; i < lxb_dom_collection_length(collection); i++)
        {
            element = lxb_dom_collection_element(collection, i);
            if (element->attr_id != nullptr)
            {
                std::string form_id((char *)element->attr_id->value->data, element->attr_id->value->length);
                if (form_id == "dl-form")
                {
                    dl_form = element;
                    break;
                }
            }
        }
        if (dl_form == nullptr)
        {
            for (size_t i = 0; i < lxb_dom_collection_length(collection); i++)
            {
                element = lxb_dom_collection_element(collection, i);
                value = lxb_dom_element_get_attribute(element, (const lxb_char_t *)"action", 6, &value_len);
                if (value == nullptr)
                    continue;

                std::string action((char *)value, value_len);
                if (action.find("vimm.net") == std::string::npos)
                    continue;

                bool has_token = false;
                for (node = NextChildElement(element); node != nullptr; node = NextElement(node))
                {
                    value = lxb_dom_element_get_attribute(lxb_dom_interface_element(node),
                                                          (const lxb_char_t *)"name", 4, &value_len);
                    if (value != nullptr && std::string((char *)value, value_len) == "token")
                    {
                        has_token = true;
                        break;
                    }
                }
                if (has_token)
                {
                    dl_form = element;
                    break;
                }
            }
        }

        std::string download_url;
        if (dl_form != nullptr)
        {
            value = lxb_dom_element_get_attribute(dl_form, (const lxb_char_t *)"action", 6, &value_len);
            if (value != nullptr)
            {
                std::string action((char *)value, value_len);
                if (action.size() >= 2 && action[0] == '/' && action[1] == '/')
                    action = "https:" + action;

                // Serialize the form fields like a browser GET submission would.
                // The site's JS enables the disabled "alt" field and sets it to the
                // dl_format select's value, but only on pages that have one; where it
                // stays disabled, a browser submission omits the field.
                std::string query;
                for (node = NextChildElement(dl_form); node != nullptr; node = NextElement(node))
                {
                    element = lxb_dom_interface_element(node);
                    value = lxb_dom_element_get_attribute(element, (const lxb_char_t *)"name", 4, &value_len);
                    if (value == nullptr)
                        continue;

                    std::string name((char *)value, value_len);
                    bool disabled = lxb_dom_element_has_attribute(element, (const lxb_char_t *)"disabled", 8);

                    std::string field_value;
                    if (name == "alt" && disabled)
                    {
                        field_value = GetSelectValue(document, "dl_format");
                        if (field_value.empty())
                            continue;
                    }
                    else if (disabled)
                        continue;
                    else
                    {
                        value = lxb_dom_element_get_attribute(element, (const lxb_char_t *)"value", 5, &value_len);
                        field_value = (value != nullptr) ? std::string((char *)value, value_len) : std::string();
                    }

                    if (!query.empty())
                        query += "&";
                    query += name + "=" + QueryEscape(field_value);
                }

                if (!query.empty())
                    download_url = action + "?" + query;
            }
        }

        lxb_dom_collection_destroy(collection, true);
        lxb_html_document_destroy(document);

        return download_url;
    }

    return "";
}
