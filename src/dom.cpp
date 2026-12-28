// SPDX-License-Identifier: MIT
// The DOM as JavaScript sees it: one native prototype (native.nodeProto) whose accessors and methods
// work on the lexbor node a wrapper holds. The prelude puts it under Node.prototype and builds
// Element, HTMLElement, Document, ... on top. Every mutation goes through here, so the browser hears
// about scripts, iframes and media the page adds.
#include <lexbor/css/css.h>
#include <lexbor/selectors/selectors.h>

#include <cstring>

#include "impl.hpp"

// (not in a header of lexbor, whose own files declare it so)
extern "C" lxb_status_t lxb_dom_element_qualified_name_set(lxb_dom_element_t *element, const lxb_char_t *prefix, size_t prefix_len, const lxb_char_t *lname, size_t lname_len);

namespace lwv {

namespace {

std::string to_string(JSContext *ctx, JSValueConst v) {
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, v);
    if (s == nullptr) return {};
    std::string out(s, len);
    JS_FreeCString(ctx, s);
    return out;
}

const lxb_char_t *u(const std::string &s) { return reinterpret_cast<const lxb_char_t *>(s.data()); }

lxb_dom_node_t *this_node(JSContext *ctx, JSValueConst this_val) {
    Frame *f = frame_of_ctx(ctx);
    return f != nullptr ? node_of(f->browser, this_val) : nullptr;
}

JSValue str(JSContext *ctx, const std::string &s) { return JS_NewStringLen(ctx, s.data(), s.size()); }

JSValue maybe(JSContext *, lxb_dom_node_t *n) {
    if (n == nullptr) return JS_NULL;
    Frame *f = frame_of_node(n);
    if (f == nullptr || f->ctx == nullptr) return JS_NULL;
    return f->browser->wrap(f, n);
}

bool is_element(lxb_dom_node_t *n) { return n != nullptr && n->type == LXB_DOM_NODE_TYPE_ELEMENT; }

lxb_dom_node_t *element_sibling(lxb_dom_node_t *n, bool next) {
    for (n = next ? n->next : n->prev; n != nullptr; n = next ? n->next : n->prev) {
        if (is_element(n)) return n;
    }
    return nullptr;
}

lxb_dom_node_t *element_child(lxb_dom_node_t *n, bool first) {
    for (n = first ? n->first_child : n->last_child; n != nullptr; n = first ? n->next : n->prev) {
        if (is_element(n)) return n;
    }
    return nullptr;
}

lxb_dom_node_t *document_node(lxb_dom_node_t *n) { return lxb_dom_interface_node(n->owner_document); }

lxb_dom_node_t *find_tag(lxb_dom_node_t *root, const char *tag) {
    for (lxb_dom_node_t *n = root->first_child; n != nullptr;) {
        if (is_element(n) && tag_name(n) == tag) return n;
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        if (n == root) break;
        n = n->next;
    }
    return nullptr;
}

template <typename F>
void walk(lxb_dom_node_t *root, F &&visit) {  // descendants of root, in document order
    for (lxb_dom_node_t *n = root->first_child; n != nullptr;) {
        visit(n);
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        if (n == root) break;
        n = n->next;
    }
}

// --- selectors ---------------------------------------------------------------------------------

lxb_css_selector_list_t *parse_selector(JSContext *ctx, Frame *f, const std::string &sel) {
    if (f->css == nullptr) {
        f->css = lxb_css_parser_create();
        lxb_css_parser_init(f->css, nullptr);
        f->selectors = lxb_selectors_create();
        lxb_selectors_init(f->selectors);
    }
    lxb_css_selector_list_t *list = lxb_css_selectors_parse(f->css, u(sel), sel.size());
    if (list == nullptr || f->css->status != LXB_STATUS_OK) {
        if (list != nullptr) lxb_css_selector_list_destroy_chain(list);
        JS_ThrowSyntaxError(ctx, "'%s' is not a valid selector", sel.c_str());
        return nullptr;
    }
    return list;
}

struct Found {
    std::vector<lxb_dom_node_t *> nodes;
    bool first_only;
};

lxb_status_t on_found(lxb_dom_node_t *node, lxb_css_selector_specificity_t, void *ctx) {
    auto *found = static_cast<Found *>(ctx);
    found->nodes.push_back(node);
    return found->first_only ? LXB_STATUS_STOP : LXB_STATUS_OK;
}

std::vector<lxb_dom_node_t *> select(JSContext *ctx, lxb_dom_node_t *root, const std::string &sel, bool first,
                                     bool *failed) {
    Frame *f = frame_of_node(root);
    Found found{{}, first};
    lxb_css_selector_list_t *list = parse_selector(ctx, f, sel);
    if (list == nullptr) {
        *failed = true;
        return {};
    }
    lxb_selectors_opt_set(f->selectors, static_cast<lxb_selectors_opt_t>(LXB_SELECTORS_OPT_MATCH_FIRST));
    lxb_selectors_find(f->selectors, root, list, on_found, &found);
    lxb_css_selector_list_destroy_chain(list);
    // Matches below root only (root itself is not a match for querySelector).
    std::erase(found.nodes, root);
    return found.nodes;
}

bool matches(JSContext *ctx, lxb_dom_node_t *node, const std::string &sel, bool *failed) {
    Frame *f = frame_of_node(node);
    lxb_css_selector_list_t *list = parse_selector(ctx, f, sel);
    if (list == nullptr) {
        *failed = true;
        return false;
    }
    Found found{{}, true};
    lxb_selectors_opt_set(f->selectors, LXB_SELECTORS_OPT_DEFAULT);
    lxb_selectors_match_node(f->selectors, node, list, on_found, &found);
    lxb_css_selector_list_destroy_chain(list);
    return !found.nodes.empty();
}

JSValue array_of(JSContext *ctx, const std::vector<lxb_dom_node_t *> &nodes) {
    JSValue arr = JS_NewArray(ctx);
    for (size_t i = 0; i < nodes.size(); ++i) JS_SetPropertyUint32(ctx, arr, i, maybe(ctx, nodes[i]));
    return arr;
}

// --- accessors -----------------------------------------------------------------------------------

enum Get {
    G_TYPE, G_NAME, G_TAG, G_LOCAL, G_NS, G_PREFIX, G_PARENT, G_PARENT_EL, G_FIRST, G_LAST, G_NEXT, G_PREV, G_FIRST_EL, G_LAST_EL,
    G_NEXT_EL, G_PREV_EL, G_CHILD_NODES, G_CHILDREN, G_TEXT, G_VALUE, G_INNER, G_OUTER, G_OWNER, G_CONNECTED,
    G_DOC_ELEMENT, G_HEAD, G_BODY, G_ATTR_NAMES, G_CONTENT
};

JSValue get(JSContext *ctx, JSValueConst this_val, int magic) {
    lxb_dom_node_t *n = this_node(ctx, this_val);
    if (n == nullptr) return JS_UNDEFINED;
    switch (magic) {
        case G_TYPE: return JS_NewInt32(ctx, n->type);
        case G_NAME:
        case G_TAG: {
            if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                size_t len = 0;
                const lxb_char_t *name = lxb_dom_element_tag_name(lxb_dom_interface_element(n), &len);
                return JS_NewStringLen(ctx, reinterpret_cast<const char *>(name), len);
            }
            if (magic == G_TAG) return JS_NULL;
            switch (n->type) {
                case LXB_DOM_NODE_TYPE_TEXT: return str(ctx, "#text");
                case LXB_DOM_NODE_TYPE_COMMENT: return str(ctx, "#comment");
                case LXB_DOM_NODE_TYPE_DOCUMENT: return str(ctx, "#document");
                case LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT: return str(ctx, "#document-fragment");
                case LXB_DOM_NODE_TYPE_DOCUMENT_TYPE: return str(ctx, "html");
                default: return str(ctx, "");
            }
        }
        case G_LOCAL: {
            if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) return JS_NULL;
            if (n->ns == LXB_NS_HTML) return str(ctx, tag_name(n));
            size_t len = 0;  // (an SVG element's has capitals)
            const lxb_char_t *name = lxb_dom_element_qualified_name(lxb_dom_interface_element(n), &len);
            const std::string all(reinterpret_cast<const char *>(name), len);
            return str(ctx, all.substr(all.find(':') == std::string::npos ? 0 : all.find(':') + 1));
        }
        case G_NS: {
            if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) return JS_NULL;
            size_t len = 0;
            const lxb_char_t *link = lxb_ns_by_id(n->owner_document->ns, n->ns, &len);
            return link != nullptr && len > 0 ? JS_NewStringLen(ctx, reinterpret_cast<const char *>(link), len) : JS_NULL;
        }
        case G_PREFIX: {
            if (n->type != LXB_DOM_NODE_TYPE_ELEMENT || n->ns == LXB_NS_HTML) return JS_NULL;
            size_t len = 0;
            const lxb_char_t *name = lxb_dom_element_qualified_name(lxb_dom_interface_element(n), &len);
            const std::string all(reinterpret_cast<const char *>(name), len);
            return all.find(':') == std::string::npos ? JS_NULL : str(ctx, all.substr(0, all.find(':')));
        }
        case G_PARENT: return maybe(ctx, n->parent);
        case G_PARENT_EL: return maybe(ctx, is_element(n->parent) ? n->parent : nullptr);
        case G_FIRST: return maybe(ctx, n->first_child);
        case G_LAST: return maybe(ctx, n->last_child);
        case G_NEXT: return maybe(ctx, n->next);
        case G_PREV: return maybe(ctx, n->prev);
        case G_FIRST_EL: return maybe(ctx, element_child(n, true));
        case G_LAST_EL: return maybe(ctx, element_child(n, false));
        case G_NEXT_EL: return maybe(ctx, element_sibling(n, true));
        case G_PREV_EL: return maybe(ctx, element_sibling(n, false));
        case G_CHILD_NODES:
        case G_CHILDREN: {
            std::vector<lxb_dom_node_t *> kids;
            for (lxb_dom_node_t *c = n->first_child; c != nullptr; c = c->next) {
                if (magic == G_CHILD_NODES || is_element(c)) kids.push_back(c);
            }
            return array_of(ctx, kids);
        }
        case G_TEXT:
            if (n->type == LXB_DOM_NODE_TYPE_DOCUMENT) return JS_NULL;
            return str(ctx, text_content(n));
        case G_VALUE:
            if (n->type == LXB_DOM_NODE_TYPE_TEXT || n->type == LXB_DOM_NODE_TYPE_COMMENT) return str(ctx, text_content(n));
            return JS_NULL;
        case G_INNER: {
            lxb_dom_node_t *content = template_content(n);
            return str(ctx, serialize(content != nullptr ? content : n, false));
        }
        case G_OUTER: return str(ctx, serialize(n, true));
        case G_OWNER: return n->type == LXB_DOM_NODE_TYPE_DOCUMENT ? JS_NULL : maybe(ctx, document_node(n));
        case G_CONNECTED: return JS_NewBool(ctx, is_connected(n));
        case G_DOC_ELEMENT: return maybe(ctx, element_child(document_node(n), true));
        case G_HEAD: return maybe(ctx, find_tag(document_node(n), "head"));
        case G_BODY: return maybe(ctx, find_tag(document_node(n), "body"));
        case G_CONTENT: return maybe(ctx, template_content(n));
        case G_ATTR_NAMES: {
            JSValue arr = JS_NewArray(ctx);
            if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) return arr;
            uint32_t i = 0;
            for (lxb_dom_attr_t *a = lxb_dom_element_first_attribute(lxb_dom_interface_element(n)); a != nullptr;
                 a = lxb_dom_element_next_attribute(a)) {
                size_t len = 0;
                const lxb_char_t *name = lxb_dom_attr_qualified_name(a, &len);
                JS_SetPropertyUint32(ctx, arr, i++, JS_NewStringLen(ctx, reinterpret_cast<const char *>(name), len));
            }
            return arr;
        }
        default: return JS_UNDEFINED;
    }
}

// For MutationObserver: what changed, told to the prelude, which keeps the observers. Nothing is gathered
// in a document that has none.
void mutation(Frame *f, const char *type, lxb_dom_node_t *target, const std::vector<lxb_dom_node_t *> &added, const std::vector<lxb_dom_node_t *> &removed,
              lxb_dom_node_t *prev, lxb_dom_node_t *next, const std::string &name = {}, const std::string *old = nullptr) {
    if (!f->observed || f->ctx == nullptr) return;
    JSContext *ctx = f->ctx;
    auto wrap = [&](lxb_dom_node_t *n) { return n != nullptr ? f->browser->wrap(f, n) : JS_NULL; };
    auto list = [&](const std::vector<lxb_dom_node_t *> &nodes) {
        JSValue a = JS_NewArray(ctx);
        for (size_t i = 0; i < nodes.size(); ++i) JS_SetPropertyUint32(ctx, a, static_cast<uint32_t>(i), wrap(nodes[i]));
        return a;
    };
    JSValue a = JS_NewArray(ctx);
    JSValue parts[] = {JS_NewString(ctx, type), wrap(target), list(added), list(removed), wrap(prev), wrap(next),
                       JS_NewStringLen(ctx, name.data(), name.size()), old != nullptr ? JS_NewStringLen(ctx, old->data(), old->size()) : JS_NULL};
    for (uint32_t i = 0; i < 8; ++i) JS_SetPropertyUint32(ctx, a, i, parts[i]);
    f->browser->call_hook(f, "mutation", a);
    JS_FreeValue(ctx, a);
}
void taken_out(Frame *f, lxb_dom_node_t *node) {  // about to leave its parent
    if (f->observed && node->parent != nullptr) mutation(f, "childList", node->parent, {}, {node}, node->prev, node->next);
}
void put_in(Frame *f, const std::vector<lxb_dom_node_t *> &nodes) {  // now beside each other in their parent
    if (f->observed && !nodes.empty()) mutation(f, "childList", nodes.front()->parent, nodes, {}, nodes.front()->prev, nodes.back()->next);
}
// Takes out what a node holds, when someone watches: they are given the nodes, so these must live on.
// Whether a script reaches a node of a tree that is in no document: the wrappers are ours, one reference each.
bool reached(Frame *f, lxb_dom_node_t *root) {
    for (lxb_dom_node_t *n = root; n != nullptr;) {
        if (const auto w = f->wrappers.find(n); w != f->wrappers.end() && JS_GetRefCount(w->second) > 1) return true;
        if (!f->shadow_roots.empty())
            if (const auto s = f->shadow_roots.find(n); s != f->shadow_roots.end() && reached(f, s->second)) return true;
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        n = n != root ? n->next : nullptr;
    }
    return false;
}

// An element about to be emptied: what scripts hold of its content lives on beside it, as in browsers.
std::vector<lxb_dom_node_t *> emptied(Frame *f, lxb_dom_node_t *node) {
    std::vector<lxb_dom_node_t *> out;
    if (!f->observed) {
        for (lxb_dom_node_t *c = node->first_child, *next; c != nullptr; c = next) {
            next = c->next;
            if (!reached(f, c)) continue;
            lxb_dom_node_remove(c);
            f->kept.insert(c);
        }
        return out;
    }
    while (node->first_child != nullptr) {
        out.push_back(node->first_child);
        f->kept.insert(node->first_child);
        lxb_dom_node_remove(node->first_child);
    }
    return out;
}
void refilled(Frame *f, lxb_dom_node_t *node, const std::vector<lxb_dom_node_t *> &before) {
    if (!f->observed) return;
    std::vector<lxb_dom_node_t *> now;
    for (lxb_dom_node_t *c = node->first_child; c != nullptr; c = c->next) now.push_back(c);
    if (!now.empty() || !before.empty()) mutation(f, "childList", node, now, before, nullptr, nullptr);
}

JSValue set(JSContext *ctx, JSValueConst this_val, JSValueConst value, int magic) {
    lxb_dom_node_t *n = this_node(ctx, this_val);
    if (n == nullptr) return JS_UNDEFINED;
    Frame *f = frame_of_node(n);
    if (f == nullptr || f->doc == nullptr) return JS_UNDEFINED;
    const std::string s = to_string(ctx, value);
    // Only what the page shows needs drawing again: not a node outside the document, nor text that
    // stays the same (players write their time display many times a second).
    bool same = false;
    const bool only_text = n->first_child == nullptr || (n->first_child == n->last_child && n->first_child->type == LXB_DOM_NODE_TYPE_TEXT);
    if ((magic == G_TEXT || magic == G_VALUE) && n->type != LXB_DOM_NODE_TYPE_DOCUMENT && only_text) {
        size_t len = 0;
        lxb_char_t *old = lxb_dom_node_text_content(n, &len);
        same = old != nullptr && len == s.size() && std::memcmp(old, s.data(), len) == 0;
        if (old != nullptr) lxb_dom_document_destroy_text(n->owner_document, old);
    }
    ++f->browser->tree_version;
    if (!same && is_connected(n)) {
        if (magic == G_TEXT || magic == G_VALUE || magic == G_INNER) f->browser->node_changed(f, n);
        else if (magic == G_OUTER) f->browser->children_changed(f, n->parent);
        else f->browser->dom_changed(f);
    }
    if (same) return JS_UNDEFINED;
    switch (magic) {
        case G_TEXT:
        case G_VALUE: {
            if (n->type == LXB_DOM_NODE_TYPE_DOCUMENT) break;
            f->browser->leaving(f, n, true);
            // A script's text set after insertion runs once if it never ran (as browsers do).
            if (n->type == LXB_DOM_NODE_TYPE_TEXT || n->type == LXB_DOM_NODE_TYPE_COMMENT) {
                const std::string was = f->observed ? text_content(n) : std::string();
                lxb_dom_node_text_content_set(n, u(s), s.size());
                mutation(f, "characterData", n, {}, {}, nullptr, nullptr, {}, &was);
            } else {
                const auto before = emptied(f, n);
                if (s.empty()) {  // nothing in it, not an empty text
                    while (n->first_child != nullptr) lxb_dom_node_destroy_deep(n->first_child);
                } else {
                    lxb_dom_node_text_content_set(n, u(s), s.size());
                }
                refilled(f, n, before);
            }
            if (n->type == LXB_DOM_NODE_TYPE_TEXT && n->parent != nullptr && tag_name(n->parent) == "script") {
                f->browser->attribute_changed(f, n->parent, "#text");
            } else if (tag_name(n) == "script") {
                f->browser->attribute_changed(f, n, "#text");
            }
            break;
        }
        case G_INNER: {
            // A template's markup goes into its contents; a shadow root (a fragment) parses as a body would.
            lxb_dom_node_t *into = template_content(n);
            if (into == nullptr && n->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) into = n;
            if (into != nullptr) {
                lxb_dom_node_t *context = n->type == LXB_DOM_NODE_TYPE_ELEMENT ? n : find_tag(document_node(n), "body");
                if (context == nullptr) break;
                lxb_dom_node_t *frag = lxb_html_document_parse_fragment(f->doc, lxb_dom_interface_element(context), u(s), s.size());
                if (frag == nullptr) return JS_ThrowSyntaxError(ctx, "innerHTML: cannot parse");
                f->browser->leaving(f, n, true);
                const auto before = emptied(f, into);
                while (into->first_child != nullptr) lxb_dom_node_destroy_deep(into->first_child);
                while (frag->first_child != nullptr) {
                    lxb_dom_node_t *c = frag->first_child;
                    lxb_dom_node_remove(c);
                    lxb_dom_node_insert_child(into, c);
                }
                lxb_dom_node_destroy(frag);
                refilled(f, into, before);
                if (into == n) f->browser->connected(f, n, false);
                f->browser->fire_blank_loads();
                break;
            }
            if (n->type != LXB_DOM_NODE_TYPE_ELEMENT) break;
            f->browser->leaving(f, n, true);
            const auto before = emptied(f, n);
            if (lxb_html_element_inner_html_set(lxb_html_interface_element(n), u(s), s.size()) == nullptr) {
                return JS_ThrowSyntaxError(ctx, "innerHTML: cannot parse");
            }
            refilled(f, n, before);
            f->browser->connected(f, n, false);  // scripts set by innerHTML never run
            f->browser->fire_blank_loads();
            break;
        }
        case G_OUTER: {
            if (n->type != LXB_DOM_NODE_TYPE_ELEMENT || n->parent == nullptr) break;
            lxb_dom_node_t *parent = n->parent;
            lxb_dom_element_t *context = is_element(parent) ? lxb_dom_interface_element(parent)
                                                            : lxb_dom_interface_element(find_tag(document_node(n), "body"));
            lxb_dom_node_t *frag = lxb_html_document_parse_fragment(f->doc, context, u(s), s.size());
            if (frag == nullptr) return JS_ThrowSyntaxError(ctx, "outerHTML: cannot parse");
            std::vector<lxb_dom_node_t *> added;
            while (frag->first_child != nullptr) {
                lxb_dom_node_t *c = frag->first_child;
                lxb_dom_node_remove(c);
                lxb_dom_node_insert_before(n, c);
                added.push_back(c);
            }
            f->browser->leaving(f, n);
            lxb_dom_node_t *prev = added.empty() ? n->prev : added.front()->prev, *next = n->next;
            lxb_dom_node_remove(n);
            mutation(f, "childList", parent, added, {n}, prev, next);
            for (lxb_dom_node_t *c : added) f->browser->connected(f, c, false);
            lxb_dom_node_destroy_deep(frag);
            f->browser->fire_blank_loads();
            break;
        }
        default: break;
    }
    return JS_UNDEFINED;
}

// --- methods -------------------------------------------------------------------------------------

enum Method {
    M_GET_ATTR, M_SET_ATTR, M_REMOVE_ATTR, M_HAS_ATTR, M_APPEND, M_INSERT_BEFORE, M_REMOVE_CHILD, M_REPLACE_CHILD,
    M_REMOVE, M_CLONE, M_CONTAINS, M_QS, M_QSA, M_BY_TAG, M_BY_CLASS, M_BY_ID, M_MATCHES, M_CLOSEST, M_CREATE_ELEMENT,
    M_CREATE_TEXT, M_CREATE_COMMENT, M_CREATE_FRAGMENT, M_WRITE, M_INSERT_ADJACENT_HTML, M_SAME_NODE,
    M_ATTACH_SHADOW, M_ADOPTED_CSS
};

std::unordered_map<lxb_dom_node_t *, lxb_dom_node_t *> &shadow_hosts() {  // shadow root -> host, every frame
    static std::unordered_map<lxb_dom_node_t *, lxb_dom_node_t *> m;
    return m;
}

// Templates in a deep clone get copies of the originals' contents (lexbor clones the children only).
void copy_template_contents(lxb_dom_node_t *from, lxb_dom_node_t *to) {
    lxb_dom_node_t *src = template_content(from), *dst = template_content(to);
    if (src != nullptr && dst != nullptr) {
        for (lxb_dom_node_t *c = src->first_child; c != nullptr; c = c->next) {
            lxb_dom_node_t *copy = lxb_dom_node_clone(c, true);
            if (copy == nullptr) continue;
            copy_template_contents(c, copy);
            lxb_dom_node_insert_child(dst, copy);
        }
    }
    for (lxb_dom_node_t *a = from->first_child, *b = to->first_child; a != nullptr && b != nullptr; a = a->next, b = b->next) {
        copy_template_contents(a, b);
    }
}

bool insertable(lxb_dom_node_t *parent, lxb_dom_node_t *child) {
    for (lxb_dom_node_t *p = parent; p != nullptr; p = p->parent) {
        if (p == child) return false;  // would make a cycle
    }
    return child->type != LXB_DOM_NODE_TYPE_DOCUMENT;
}

// A node of another document (an iframe's) joins this one's: a copy in this document's memory, which takes
// over the JavaScript objects of the original and of what is in it.
lxb_dom_node_t *adopt(Frame *to, Frame *from, lxb_dom_node_t *node) {
    lxb_dom_node_t *copy = lxb_dom_document_import_node(lxb_dom_interface_document(to->doc), node, true);
    if (copy == nullptr) return node;
    from->browser->leaving(from, node);
    ++from->browser->tree_version;
    if (node->parent != nullptr && is_connected(node)) from->browser->children_changed(from, node->parent);
    std::function<void(lxb_dom_node_t *, lxb_dom_node_t *)> move = [&](lxb_dom_node_t *a, lxb_dom_node_t *b) {
        if (auto it = from->wrappers.find(a); it != from->wrappers.end()) {
            JS_SetOpaque(it->second, b);
            to->wrappers[b] = it->second;
            from->wrappers.erase(it);
        }
        for (a = a->first_child, b = b->first_child; a != nullptr && b != nullptr; a = a->next, b = b->next) move(a, b);
    };
    move(node, copy);
    if (node->parent != nullptr) lxb_dom_node_remove(node);
    lxb_dom_node_destroy_deep(node);
    return copy;
}

// Inserts child (a fragment's children when it is one) before ref, or at the end; returns child.
JSValue insert(JSContext *ctx, lxb_dom_node_t *parent, lxb_dom_node_t *child, lxb_dom_node_t *ref, JSValueConst ret, lxb_dom_node_t *replaced = nullptr) {
    Frame *f = frame_of_node(parent);
    if (f == nullptr || f->doc == nullptr) return JS_ThrowTypeError(ctx, "the document is gone");
    if (!insertable(parent, child)) return JS_ThrowTypeError(ctx, "HierarchyRequestError");
    if (ref != nullptr && ref->parent != parent) return JS_ThrowTypeError(ctx, "NotFoundError: reference node is not a child");
    std::vector<lxb_dom_node_t *> moved;
    if (child->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
        for (lxb_dom_node_t *c = child->first_child; c != nullptr; c = c->next) moved.push_back(c);
    } else {
        moved.push_back(child);
    }
    for (lxb_dom_node_t *&m : moved) {
        if (Frame *from = frame_of_node(m); from != nullptr && from != f) m = adopt(f, from, m);
        if (m == ref) continue;
        if (m->parent != nullptr) {
            f->browser->leaving(f, m);  // an iframe that moves loads again, as in browsers
            taken_out(f, m);
            lxb_dom_node_remove(m);
        }
        if (ref != nullptr) {
            lxb_dom_node_insert_before(ref, m);
        } else {
            lxb_dom_node_insert_child(parent, m);
        }
    }
    if (replaced != nullptr && replaced->parent == parent && replaced != child) {
        f->browser->leaving(f, replaced);
        lxb_dom_node_t *prev = moved.empty() ? replaced->prev : moved.front()->prev, *next = replaced->next;
        lxb_dom_node_remove(replaced);
        mutation(f, "childList", parent, moved, {replaced}, prev, next);
    } else {
        put_in(f, moved);
    }
    for (lxb_dom_node_t *m : moved) f->browser->connected(f, m, true);
    f->browser->fire_blank_loads();
    return JS_DupValue(ctx, ret);
}

JSValue call(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic) {
    lxb_dom_node_t *n = this_node(ctx, this_val);
    Frame *f = n != nullptr ? frame_of_node(n) : nullptr;
    if (f == nullptr || f->doc == nullptr) return JS_ThrowTypeError(ctx, "Illegal invocation");
    Browser::Impl *b = f->browser;
    auto arg = [&](int i) { return i < argc ? to_string(ctx, argv[i]) : std::string(); };
    auto node_arg = [&](int i) { return i < argc ? node_of(b, argv[i]) : nullptr; };
    lxb_dom_element_t *el = n->type == LXB_DOM_NODE_TYPE_ELEMENT ? lxb_dom_interface_element(n) : nullptr;
    bool failed = false;
    switch (magic) {  // live lists may have other nodes now, in the document or not
        case M_SET_ATTR: case M_REMOVE_ATTR:
            if (!is_connected(n)) ++b->tree_version;  // (else attr_changed() says)
            break;
        case M_APPEND: case M_INSERT_BEFORE: case M_REPLACE_CHILD: case M_REMOVE_CHILD: case M_REMOVE: case M_INSERT_ADJACENT_HTML: ++b->tree_version; break;
        default: break;
    }
    switch (magic) {
        case M_SET_ATTR: {
            // An attribute set to the value it has changes nothing that is drawn.
            if (el == nullptr || !is_connected(n)) break;
            std::string name = arg(0);
            for (char &c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const std::string value = arg(1);
            size_t len = 0;
            const lxb_char_t *old = lxb_dom_element_get_attribute(el, u(name), name.size(), &len);
            if (old == nullptr || len != value.size() || std::memcmp(old, value.data(), len) != 0) b->attr_changed(f, n, name);
            break;
        }
        case M_APPEND: case M_INSERT_BEFORE: case M_REPLACE_CHILD: {
            // Into the document, or a node taken out of it.
            lxb_dom_node_t *child = node_arg(0);
            // The parent, and where a moved child comes from.
            if (is_connected(n)) b->children_changed(f, n);
            if (child != nullptr && child->parent != nullptr && is_connected(child)) b->children_changed(f, child->parent);
            break;
        }
        case M_REMOVE_ATTR:
            if (is_connected(n)) {
                std::string name = arg(0);
                for (char &c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                b->attr_changed(f, n, name);
            }
            break;
        case M_REMOVE_CHILD:
            if (is_connected(n)) b->children_changed(f, n);
            break;
        case M_REMOVE:
            if (is_connected(n) && n->parent != nullptr) b->children_changed(f, n->parent);
            break;
        case M_INSERT_ADJACENT_HTML:  // inside it or beside it
            if (is_connected(n)) {
                b->children_changed(f, n);
                if (n->parent != nullptr) b->children_changed(f, n->parent);
            }
            break;
        case M_WRITE:
            b->dom_changed(f);
            break;
        default: break;
    }
    switch (magic) {
        case M_GET_ATTR:
            if (el == nullptr || !has_attr(n, arg(0).c_str())) return JS_NULL;
            return str(ctx, attr(n, arg(0).c_str()));
        case M_SET_ATTR: {
            if (el == nullptr) return JS_UNDEFINED;
            std::string name = arg(0), value = arg(1);
            if (n->ns == LXB_NS_HTML)  // (SVG's have capitals: viewBox)
                for (char &c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const std::string was = f->observed ? attr(n, name.c_str()) : std::string();
            const bool had = f->observed && has_attr(n, name.c_str());
            lxb_dom_element_set_attribute(el, u(name), name.size(), u(value), value.size());
            mutation(f, "attributes", n, {}, {}, nullptr, nullptr, name, had ? &was : nullptr);
            for (char &c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            b->attribute_changed(f, n, name);
            return JS_UNDEFINED;
        }
        case M_REMOVE_ATTR: {
            if (el != nullptr) {
                const std::string name = arg(0);
                if (f->observed && has_attr(n, name.c_str())) {
                    const std::string was = attr(n, name.c_str());
                    mutation(f, "attributes", n, {}, {}, nullptr, nullptr, name, &was);
                }
                lxb_dom_element_remove_attribute(el, u(name), name.size());
            }
            return JS_UNDEFINED;
        }
        case M_HAS_ATTR: return JS_NewBool(ctx, el != nullptr && has_attr(n, arg(0).c_str()));
        case M_APPEND: {
            lxb_dom_node_t *c = node_arg(0);
            if (c == nullptr) return JS_ThrowTypeError(ctx, "appendChild: not a node");
            return insert(ctx, n, c, nullptr, argv[0]);
        }
        case M_INSERT_BEFORE: {
            lxb_dom_node_t *c = node_arg(0);
            if (c == nullptr) return JS_ThrowTypeError(ctx, "insertBefore: not a node");
            return insert(ctx, n, c, node_arg(1), argv[0]);
        }
        case M_REMOVE_CHILD: {
            lxb_dom_node_t *c = node_arg(0);
            if (c == nullptr || c->parent != n) return JS_ThrowTypeError(ctx, "NotFoundError: not a child");
            b->leaving(f, c);
            taken_out(f, c);
            lxb_dom_node_remove(c);
            return JS_DupValue(ctx, argv[0]);
        }
        case M_REPLACE_CHILD: {
            lxb_dom_node_t *c = node_arg(0), *old = node_arg(1);
            if (c == nullptr || old == nullptr || old->parent != n) return JS_ThrowTypeError(ctx, "NotFoundError");
            JSValue r = insert(ctx, n, c, old, argv[0], old);
            if (JS_IsException(r)) return r;
            JS_FreeValue(ctx, r);
            return JS_DupValue(ctx, argv[1]);
        }
        case M_REMOVE:
            if (n->parent != nullptr) {
                b->leaving(f, n);
                taken_out(f, n);
                lxb_dom_node_remove(n);
            }
            return JS_UNDEFINED;
        case M_CLONE: {
            const bool deep = argc > 0 && JS_ToBool(ctx, argv[0]);
            lxb_dom_node_t *c = lxb_dom_node_clone(n, deep);
            if (c != nullptr && deep) copy_template_contents(n, c);
            return maybe(ctx, c);
        }
        case M_CONTAINS: {
            lxb_dom_node_t *c = node_arg(0);
            for (; c != nullptr; c = c->parent) {
                if (c == n) return JS_TRUE;
            }
            return JS_FALSE;
        }
        case M_QS:
        case M_QSA: {
            auto found = select(ctx, n, arg(0), magic == M_QS, &failed);
            if (failed) return JS_EXCEPTION;
            if (magic == M_QS) return maybe(ctx, found.empty() ? nullptr : found[0]);
            return array_of(ctx, found);
        }
        case M_BY_TAG: {
            std::string tag = arg(0);
            for (char &c : tag) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            std::vector<lxb_dom_node_t *> out;
            walk(n, [&](lxb_dom_node_t *c) {
                if (is_element(c) && (tag == "*" || tag_name(c) == tag)) out.push_back(c);
            });
            return array_of(ctx, out);
        }
        case M_BY_CLASS: {
            // Every class in the argument must be present.
            std::vector<std::string> want;
            const std::string s = arg(0);
            for (size_t i = 0; i < s.size();) {
                size_t j = s.find_first_of(" \t\n\r\f", i);
                if (j == std::string::npos) j = s.size();
                if (j > i) want.push_back(s.substr(i, j - i));
                i = j + 1;
            }
            std::vector<lxb_dom_node_t *> out;
            walk(n, [&](lxb_dom_node_t *c) {
                if (!is_element(c) || want.empty()) return;
                const std::string cls = " " + attr(c, "class") + " ";
                std::string norm = cls;
                for (char &ch : norm) {
                    if (ch == '\t' || ch == '\n' || ch == '\r' || ch == '\f') ch = ' ';
                }
                for (const auto &w : want) {
                    if (norm.find(" " + w + " ") == std::string::npos) return;
                }
                out.push_back(c);
            });
            return array_of(ctx, out);
        }
        case M_BY_ID: {
            const std::string id = arg(0);
            lxb_dom_node_t *hit = nullptr;
            walk(n, [&](lxb_dom_node_t *c) {
                if (hit == nullptr && is_element(c) && has_attr(c, "id") && attr(c, "id") == id) hit = c;
            });
            return maybe(ctx, hit);
        }
        case M_MATCHES: {
            if (!is_element(n)) return JS_FALSE;
            const bool m = matches(ctx, n, arg(0), &failed);
            return failed ? JS_EXCEPTION : JS_NewBool(ctx, m);
        }
        case M_CLOSEST: {
            for (lxb_dom_node_t *p = n; is_element(p); p = p->parent) {
                const bool m = matches(ctx, p, arg(0), &failed);
                if (failed) return JS_EXCEPTION;
                if (m) return maybe(ctx, p);
            }
            return JS_NULL;
        }
        case M_CREATE_ELEMENT: {  // (name[, namespace]): with one that is not HTML's, the name as it is written
            std::string tag = arg(0);
            if (argc > 1 && JS_IsString(argv[1])) {
                const std::string ns = arg(1);
                const size_t colon = tag.find(':');
                const std::string prefix = colon == std::string::npos ? "" : tag.substr(0, colon), local = colon == std::string::npos ? tag : tag.substr(colon + 1);
                if (local.empty()) return JS_ThrowTypeError(ctx, "InvalidCharacterError");
                lxb_dom_element_t *e = lxb_dom_element_create(lxb_dom_interface_document(f->doc), u(local), local.size(), u(ns), ns.size(), nullptr, 0, nullptr, 0, true);
                if (e != nullptr) lxb_dom_element_qualified_name_set(e, prefix.empty() ? nullptr : u(prefix), prefix.size(), u(local), local.size());
                return maybe(ctx, e != nullptr ? lxb_dom_interface_node(e) : nullptr);
            }
            for (char &c : tag) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (tag.empty()) return JS_ThrowTypeError(ctx, "InvalidCharacterError");
            lxb_dom_element_t *e = lxb_dom_document_create_element(lxb_dom_interface_document(f->doc), u(tag), tag.size(), nullptr);
            return maybe(ctx, lxb_dom_interface_node(e));
        }
        case M_CREATE_TEXT:
        case M_CREATE_COMMENT: {
            const std::string s = arg(0);
            lxb_dom_document_t *d = lxb_dom_interface_document(f->doc);
            lxb_dom_node_t *t = magic == M_CREATE_TEXT
                                    ? lxb_dom_interface_node(lxb_dom_document_create_text_node(d, u(s), s.size()))
                                    : lxb_dom_interface_node(lxb_dom_document_create_comment(d, u(s), s.size()));
            return maybe(ctx, t);
        }
        case M_CREATE_FRAGMENT:
            return maybe(ctx, lxb_dom_interface_node(lxb_dom_document_create_document_fragment(lxb_dom_interface_document(f->doc))));
        case M_WRITE: {
            // document.write during the first script run goes where the running script is; later it is
            // appended to <body> (browsers would replace the document; pages rarely rely on that).
            std::string html;
            for (int i = 0; i < argc; ++i) html += to_string(ctx, argv[i]);
            lxb_dom_node_t *at = f->current_script;
            lxb_dom_node_t *parent = at != nullptr ? at->parent : find_tag(document_node(n), "body");
            if (parent == nullptr) return JS_UNDEFINED;
            lxb_dom_element_t *context = is_element(parent) ? lxb_dom_interface_element(parent)
                                                            : lxb_dom_interface_element(find_tag(document_node(n), "body"));
            lxb_dom_node_t *frag = lxb_html_document_parse_fragment(f->doc, context, u(html), html.size());
            if (frag == nullptr) return JS_UNDEFINED;
            lxb_dom_node_t *after = at;
            std::vector<lxb_dom_node_t *> moved;
            while (frag->first_child != nullptr) {
                lxb_dom_node_t *c = frag->first_child;
                lxb_dom_node_remove(c);
                if (after != nullptr) {
                    lxb_dom_node_insert_after(after, c);
                    after = c;
                } else {
                    lxb_dom_node_insert_child(parent, c);
                }
                moved.push_back(c);
            }
            lxb_dom_node_destroy(frag);
            // Written scripts run: in order with the page's own when it is still loading (the in-order
            // run finds them), otherwise as dynamic scripts.
            put_in(f, moved);
            f->writing = true;
            for (lxb_dom_node_t *m : moved) b->connected(f, m, true);
            f->writing = false;
            b->fire_blank_loads();
            return JS_UNDEFINED;
        }
        case M_INSERT_ADJACENT_HTML: {
            if (!is_element(n)) return JS_UNDEFINED;
            std::string where = arg(0), html = arg(1);
            for (char &c : where) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            lxb_dom_node_t *ctx_node = (where == "beforebegin" || where == "afterend") ? n->parent : n;
            if (!is_element(ctx_node)) return JS_UNDEFINED;
            lxb_dom_node_t *frag = lxb_html_document_parse_fragment(f->doc, lxb_dom_interface_element(ctx_node), u(html), html.size());
            if (frag == nullptr) return JS_UNDEFINED;
            std::vector<lxb_dom_node_t *> moved;
            lxb_dom_node_t *after = n;
            while (frag->first_child != nullptr) {
                lxb_dom_node_t *c = frag->first_child;
                lxb_dom_node_remove(c);
                if (where == "beforebegin") {
                    lxb_dom_node_insert_before(n, c);
                } else if (where == "afterbegin") {
                    if (n->first_child != nullptr && moved.empty()) {
                        lxb_dom_node_insert_before(n->first_child, c);
                    } else if (!moved.empty()) {
                        lxb_dom_node_insert_after(moved.back(), c);
                    } else {
                        lxb_dom_node_insert_child(n, c);
                    }
                } else if (where == "beforeend") {
                    lxb_dom_node_insert_child(n, c);
                } else {  // afterend
                    lxb_dom_node_insert_after(after, c);
                    after = c;
                }
                moved.push_back(c);
            }
            lxb_dom_node_destroy(frag);
            put_in(f, moved);
            for (lxb_dom_node_t *m : moved) b->connected(f, m, false);
            b->fire_blank_loads();
            return JS_UNDEFINED;
        }
        case M_SAME_NODE: return JS_NewBool(ctx, node_arg(0) == n);
        case M_ATTACH_SHADOW: {
            if (!is_element(n)) return JS_ThrowTypeError(ctx, "attachShadow: not an element");
            if (f->shadow_roots.count(n)) return JS_ThrowTypeError(ctx, "NotSupportedError: the element already has a shadow root");
            lxb_dom_node_t *root = lxb_dom_interface_node(lxb_dom_document_create_document_fragment(lxb_dom_interface_document(f->doc)));
            if (root == nullptr) return JS_ThrowOutOfMemory(ctx);
            f->shadow_roots[n] = root;
            shadow_hosts()[root] = n;
            f->browser->node_changed(f, n);  // the host shows its shadow tree now
            return maybe(ctx, root);
        }
        case M_ADOPTED_CSS: {
            const std::string css = arg(0);
            const auto had = f->adopted_css.find(n);
            if (had == f->adopted_css.end() ? css.empty() : had->second == css) return JS_UNDEFINED;
            if (css.empty()) f->adopted_css.erase(n);
            else f->adopted_css[n] = css;
            // A shadow root's: only its tree looks different (and if no tree had such styles, View::update sees that).
            const auto host = shadow_hosts().find(n);
            if (host == shadow_hosts().end()) f->browser->dom_changed(f);
            else if (is_connected(host->second)) f->browser->node_changed(f, host->second);
            return JS_UNDEFINED;
        }
        default: return JS_UNDEFINED;
    }
}

JSValue attr_names(JSContext *ctx, JSValueConst this_val, int, JSValueConst *, int) { return get(ctx, this_val, G_ATTR_NAMES); }

const JSCFunctionListEntry kNodeProto[] = {
    JS_CGETSET_MAGIC_DEF("nodeType", get, nullptr, G_TYPE),
    JS_CGETSET_MAGIC_DEF("nodeName", get, nullptr, G_NAME),
    JS_CGETSET_MAGIC_DEF("tagName", get, nullptr, G_TAG),
    JS_CGETSET_MAGIC_DEF("localName", get, nullptr, G_LOCAL),
    JS_CGETSET_MAGIC_DEF("namespaceURI", get, nullptr, G_NS),
    JS_CGETSET_MAGIC_DEF("prefix", get, nullptr, G_PREFIX),
    JS_CGETSET_MAGIC_DEF("parentNode", get, nullptr, G_PARENT),
    JS_CGETSET_MAGIC_DEF("parentElement", get, nullptr, G_PARENT_EL),
    JS_CGETSET_MAGIC_DEF("firstChild", get, nullptr, G_FIRST),
    JS_CGETSET_MAGIC_DEF("lastChild", get, nullptr, G_LAST),
    JS_CGETSET_MAGIC_DEF("nextSibling", get, nullptr, G_NEXT),
    JS_CGETSET_MAGIC_DEF("previousSibling", get, nullptr, G_PREV),
    JS_CGETSET_MAGIC_DEF("firstElementChild", get, nullptr, G_FIRST_EL),
    JS_CGETSET_MAGIC_DEF("lastElementChild", get, nullptr, G_LAST_EL),
    JS_CGETSET_MAGIC_DEF("nextElementSibling", get, nullptr, G_NEXT_EL),
    JS_CGETSET_MAGIC_DEF("previousElementSibling", get, nullptr, G_PREV_EL),
    JS_CGETSET_MAGIC_DEF("_childNodes", get, nullptr, G_CHILD_NODES),
    JS_CGETSET_MAGIC_DEF("_children", get, nullptr, G_CHILDREN),
    JS_CGETSET_MAGIC_DEF("textContent", get, set, G_TEXT),
    JS_CGETSET_MAGIC_DEF("nodeValue", get, set, G_VALUE),
    JS_CGETSET_MAGIC_DEF("data", get, set, G_VALUE),
    JS_CGETSET_MAGIC_DEF("innerHTML", get, set, G_INNER),
    JS_CGETSET_MAGIC_DEF("outerHTML", get, set, G_OUTER),
    JS_CGETSET_MAGIC_DEF("ownerDocument", get, nullptr, G_OWNER),
    JS_CGETSET_MAGIC_DEF("isConnected", get, nullptr, G_CONNECTED),
    JS_CGETSET_MAGIC_DEF("documentElement", get, nullptr, G_DOC_ELEMENT),
    JS_CGETSET_MAGIC_DEF("head", get, nullptr, G_HEAD),
    JS_CGETSET_MAGIC_DEF("body", get, nullptr, G_BODY),
    JS_CFUNC_MAGIC_DEF("getAttributeNames", 0, attr_names, 0),
    JS_CFUNC_MAGIC_DEF("getAttribute", 1, call, M_GET_ATTR),
    JS_CFUNC_MAGIC_DEF("setAttribute", 2, call, M_SET_ATTR),
    JS_CFUNC_MAGIC_DEF("removeAttribute", 1, call, M_REMOVE_ATTR),
    JS_CFUNC_MAGIC_DEF("hasAttribute", 1, call, M_HAS_ATTR),
    JS_CFUNC_MAGIC_DEF("appendChild", 1, call, M_APPEND),
    JS_CFUNC_MAGIC_DEF("insertBefore", 2, call, M_INSERT_BEFORE),
    JS_CFUNC_MAGIC_DEF("removeChild", 1, call, M_REMOVE_CHILD),
    JS_CFUNC_MAGIC_DEF("replaceChild", 2, call, M_REPLACE_CHILD),
    JS_CFUNC_MAGIC_DEF("remove", 0, call, M_REMOVE),
    JS_CFUNC_MAGIC_DEF("cloneNode", 1, call, M_CLONE),
    JS_CFUNC_MAGIC_DEF("contains", 1, call, M_CONTAINS),
    JS_CFUNC_MAGIC_DEF("querySelector", 1, call, M_QS),
    JS_CFUNC_MAGIC_DEF("_querySelectorAll", 1, call, M_QSA),
    JS_CFUNC_MAGIC_DEF("_getElementsByTagName", 1, call, M_BY_TAG),
    JS_CFUNC_MAGIC_DEF("_getElementsByClassName", 1, call, M_BY_CLASS),
    JS_CFUNC_MAGIC_DEF("getElementById", 1, call, M_BY_ID),
    JS_CFUNC_MAGIC_DEF("matches", 1, call, M_MATCHES),
    JS_CFUNC_MAGIC_DEF("closest", 1, call, M_CLOSEST),
    JS_CFUNC_MAGIC_DEF("createElement", 1, call, M_CREATE_ELEMENT),
    JS_CFUNC_MAGIC_DEF("createTextNode", 1, call, M_CREATE_TEXT),
    JS_CFUNC_MAGIC_DEF("createComment", 1, call, M_CREATE_COMMENT),
    JS_CFUNC_MAGIC_DEF("createDocumentFragment", 0, call, M_CREATE_FRAGMENT),
    JS_CFUNC_MAGIC_DEF("write", 1, call, M_WRITE),
    JS_CFUNC_MAGIC_DEF("insertAdjacentHTML", 2, call, M_INSERT_ADJACENT_HTML),
    JS_CFUNC_MAGIC_DEF("isSameNode", 1, call, M_SAME_NODE),
    JS_CFUNC_MAGIC_DEF("_attachShadow", 0, call, M_ATTACH_SHADOW),
    JS_CFUNC_MAGIC_DEF("_setAdoptedCss", 1, call, M_ADOPTED_CSS),
    JS_CGETSET_MAGIC_DEF("_templateContent", get, nullptr, G_CONTENT),
};

}  // namespace

lxb_dom_node_t *node_of(Browser::Impl *b, JSValueConst value) {
    return static_cast<lxb_dom_node_t *>(JS_GetOpaque(value, b->node_class));
}

Frame *frame_of_node(lxb_dom_node_t *node) {
    return node != nullptr && node->owner_document != nullptr ? static_cast<Frame *>(node->owner_document->user) : nullptr;
}

bool is_connected(lxb_dom_node_t *node) {
    for (;;) {
        while (node->parent != nullptr) node = node->parent;
        if (node->type == LXB_DOM_NODE_TYPE_DOCUMENT) return true;
        lxb_dom_node_t *host = shadow_host(node);
        if (host == nullptr) return false;
        node = host;
    }
}

lxb_dom_node_t *shadow_host(lxb_dom_node_t *fragment) {
    if (fragment == nullptr || fragment->type != LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) return nullptr;
    auto it = shadow_hosts().find(fragment);
    return it != shadow_hosts().end() ? it->second : nullptr;
}

void forget_shadow_roots(Frame *frame) {
    for (auto &[host, root] : frame->shadow_roots) {
        (void)host;
        shadow_hosts().erase(root);
    }
    frame->shadow_roots.clear();
    frame->adopted_css.clear();
}

lxb_dom_node_t *template_content(lxb_dom_node_t *node) {
    if (node == nullptr || node->type != LXB_DOM_NODE_TYPE_ELEMENT || node->local_name != LXB_TAG_TEMPLATE) return nullptr;
    lxb_html_template_element_t *t = lxb_html_interface_template(node);
    return t->content != nullptr ? lxb_dom_interface_node(t->content) : nullptr;
}

std::string tag_name(lxb_dom_node_t *node) {
    if (node == nullptr || node->type != LXB_DOM_NODE_TYPE_ELEMENT) return {};
    size_t len = 0;
    const lxb_char_t *name = lxb_dom_element_local_name(lxb_dom_interface_element(node), &len);
    return std::string(reinterpret_cast<const char *>(name), len);
}

bool has_attr(lxb_dom_node_t *node, const char *name) {
    if (node == nullptr || node->type != LXB_DOM_NODE_TYPE_ELEMENT) return false;
    return lxb_dom_element_has_attribute(lxb_dom_interface_element(node), reinterpret_cast<const lxb_char_t *>(name),
                                         std::strlen(name));
}

std::string attr(lxb_dom_node_t *node, const char *name) {
    if (node == nullptr || node->type != LXB_DOM_NODE_TYPE_ELEMENT) return {};
    size_t len = 0;
    const lxb_char_t *v = lxb_dom_element_get_attribute(lxb_dom_interface_element(node),
                                                        reinterpret_cast<const lxb_char_t *>(name), std::strlen(name), &len);
    return v != nullptr ? std::string(reinterpret_cast<const char *>(v), len) : std::string();
}

std::string text_content(lxb_dom_node_t *node) {
    size_t len = 0;
    lxb_char_t *t = lxb_dom_node_text_content(node, &len);
    if (t == nullptr) return {};
    std::string out(reinterpret_cast<const char *>(t), len);
    lxb_dom_document_destroy_text(node->owner_document, t);
    return out;
}

std::string serialize(lxb_dom_node_t *node, bool outer) {
    lexbor_str_t s{};
    const lxb_status_t st = outer ? lxb_html_serialize_tree_str(node, &s) : lxb_html_serialize_deep_str(node, &s);
    std::string out;
    if (st == LXB_STATUS_OK && s.data != nullptr) out.assign(reinterpret_cast<const char *>(s.data), s.length);
    if (s.data != nullptr) lexbor_str_destroy(&s, node->owner_document->text, false);
    return out;
}

void Frame::free_kept() {
    if (kept.size() < keep_most) return;
    const std::set<lxb_dom_node_t *> all = kept;
    for (lxb_dom_node_t *n : all) {
        if (!kept.count(n)) continue;  // went with another
        if (n->parent != nullptr) kept.erase(n);  // in a tree again
        else if (!reached(this, n)) lxb_dom_node_destroy_deep(n);
    }
    keep_most = std::max<size_t>(64, kept.size() * 2);
}

void wrapper_destroyed(Frame *frame, lxb_dom_node_t *node) {
    if (!frame->kept.empty()) frame->kept.erase(node);
    frame->script_loads.erase(node);
    frame->not_async.erase(node);
    auto &any = frame->async_scripts;
    auto &ordered = frame->ordered_scripts;
    const size_t waiting = any.size() + ordered.size();
    if (waiting > 0) {
        any.erase(std::remove(any.begin(), any.end(), node), any.end());
        ordered.erase(std::remove(ordered.begin(), ordered.end(), node), ordered.end());
        if (any.size() + ordered.size() < waiting && frame->ctx != nullptr) frame->browser->script_done(frame);
    }
    if (!frame->changes.empty()) frame->changes.erase(node);  // a removed node: its parent is listed
    if (!frame->values.empty()) frame->values.erase(node);
    if (!frame->carets.empty()) frame->carets.erase(node);
    if (frame->focused == node) frame->focused = nullptr;
    if (frame->hovered == node) frame->hovered = nullptr;
    if (frame->pressed == node) frame->pressed = nullptr;
    if (!frame->layers.empty()) std::erase_if(frame->layers, [node](const Frame::Layer &l) { return l.node == node; });
    if (!frame->canvases.empty()) frame->canvases.erase(node);
    if (!frame->chosen_images.empty()) frame->chosen_images.erase(node);
    if (!frame->slot_hosts.empty()) frame->slot_hosts.erase(node);
    if (frame->browser->node_gone && node->type == LXB_DOM_NODE_TYPE_ELEMENT) frame->browser->node_gone(frame, node);
    if (!frame->children.empty()) frame->browser->unload(frame, node);
    if (auto s = frame->shadow_roots.find(node); s != frame->shadow_roots.end()) {
        shadow_hosts().erase(s->second);
        frame->shadow_roots.erase(s);
    }
    frame->links.erase(node);
    auto it = frame->wrappers.find(node);
    if (it == frame->wrappers.end()) return;
    JS_SetOpaque(it->second, nullptr);  // the JavaScript object stays; it no longer reaches the node
    JS_FreeValue(frame->ctx, it->second);
    frame->wrappers.erase(it);
    frame->started_scripts.erase(node);
}

void install_dom(Browser::Impl *, Frame *frame, JSValue native) {
    JSValue proto = JS_NewObject(frame->ctx);
    JS_SetPropertyFunctionList(frame->ctx, proto, kNodeProto, sizeof(kNodeProto) / sizeof(kNodeProto[0]));
    JS_SetPropertyStr(frame->ctx, native, "nodeProto", proto);
}

}  // namespace lwv
