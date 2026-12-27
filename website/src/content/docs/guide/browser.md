---
title: Browser
description: A minimal text browser that fetches a web page and shows its main readable content.
sidebar:
  order: 12
---

The badge includes a minimal **text browser** that fetches a web page over Wi-Fi
and shows its main readable content as scrollable text. It strips away
navigation, ads, sidebars, scripts and styling, keeping the article body. Open
it from **Tools → Browser**.

It needs an active Wi-Fi connection (see [Wi-Fi & time](/guide/wifi-time/)). When
offline, the browser shows a message pointing to the Wi-Fi settings.

## Home screen

Opening Browser shows the **bookmarks list**. The first entry is **Open
webpage**; the rest are your saved bookmarks.

- **Y** opens the selected entry.
- **Open webpage** prompts for a URL (pre-filled with `https://`) and loads it.
- **3** on a bookmark opens a menu with **Delete bookmark**.
- **N** leaves the browser.

## Reading a page

While a page is shown, the footer displays the current URL, which after a
redirect is the address the page actually came from. When a link is selected,
the footer shows that link's target address; when the submit control of a form
is selected, it shows where the form is sent. The keys follow the address in
the footer (`[Y] Links [3] Menu [N] Back`, with a selection `[Y] OK`). The address
starts with the host name; only a plain `http://` page shows its scheme. A long
address is shortened with `..` so the keys stay readable: the path loses its
end, a long host name its beginning, so the domain that owns the page stays
visible.

- **2 / 8** scroll up and down.
- **4 / 6** select the previous / next interactive element: an in-page link, a
  form checkbox, or a submit control. The selection is highlighted and scrolled
  into view.
- **Y** activates the selection: it follows a link, toggles a checkbox, or
  submits a form. With nothing selected, **Y** opens the full links list.
- **N** (short) goes back to the previous page; on the first page it returns to
  the bookmarks list.
- **N** (long press) closes the page and returns to the bookmarks list.
- **3** opens the context menu:
  - **Links**: the numbered list of links on the page.
  - **View source**: show the page's raw HTML, unrendered.
  - **View full page** / **View readable**: toggle the content filter: full page
    keeps every block, readable shows only the extracted main content.
  - **Bookmark**: save the current page (hidden once it is bookmarked).

In-page links are shown as underlined text (the link's label, like a web
browser). Only `http://` and `https://` links are links; other targets
(`mailto:`, `javascript:` and the like) stay plain text. **Bold** text is rendered heavier and ~~struck-through~~ text with a
line; italics are shown as plain text. Form checkboxes render as `[ ]` / `[x]`
and the submit control as `[>]`.

To open a different page, press **N** back to the bookmarks list and choose
**Open webpage**. Only `http://` and `https://` addresses can be opened.

## Loading

While a page loads, a **Loading...** notice is shown. **N** (short or long)
cancels the load and keeps the current page. A load, including all of its
redirects, gives up after 30 seconds with "The page took too long to load."
Locking the badge cancels a running load; a page never appears over the lock
screen.

The browser follows up to five redirects. A redirect from an `https://` page to
a plain `http://` page is refused. A server error (HTTP status 400 or higher) is
shown as a message with the status code instead of the error page. Pages larger
than the browser can hold are shortened, and a note at the end says so.

## Bookmarks

Bookmarks are saved on the device and persist across reboots. Add the current
page with **Bookmark** in the page context menu; remove one with **3 → Delete
bookmark** on the home screen.

## Source selection

The browser extracts the requested page's main content by text density. If
little readable text can be extracted, the page's title and description are
shown as a summary card.

When a lighter version of a page exists, the browser shows it in place of the
page, choosing the first of: a known text-only mirror of the site, the AMP
variant the page advertises. The RSS or Atom feed the page advertises replaces
the page only when the page has no readable article, that is no text block
(paragraph, list item, quote or code, not a heading) with 200 or more characters
of text (spaces not counted) of which at most a fifth is link text (a typical
home page or section index); on an article page the feed stays a link at the
end. Without an article the feed comes before the AMP variant. A plain `http://`
feed or AMP variant never replaces an `https://` page, and one on another site
never replaces any page; it stays a link. Two addresses are on the same site when
their hosts are equal or one is a subdomain of the other. An AMP variant or feed
loaded this way may redirect only within the site of the page. If the chosen version
cannot be loaded, the page itself is shown. History, bookmarks and reload keep
the address of the page you opened. **View full page** shows the page itself with
every block.

The lighter versions the shown page advertises are also offered as links at its
end, lightest first: **Text version**, **Feed** and **AMP version**. Following
one of these links, or an item of a feed, loads exactly that address.

Opening a feed shows the list of its items as links, followed by the body of
the newest item.

## Captive portal login

Many public Wi-Fi hotspots require a login on a portal page (an "I agree" or
"Connect" button) before granting internet access.

- Each time you open the browser it checks for a captive portal with one plain
  HTTP request to `http://connectivitycheck.gstatic.com/generate_204` (no
  cookies). Nothing is sent while the browser is closed, so a portal is only
  found once you open the browser. When one is detected, a **"Captive portal
  found. Log in now?"** prompt appears on the browser home screen: **Y** loads
  the portal page, **N** dismisses it.
- The **Captive portal login** entry also appears on the Browser home screen
  while a portal is detected (it is hidden on normal networks).
- The portal page renders with its accept form inline. Select the terms checkbox
  with **4 / 6**, toggle it with **Y**, then select the **[>]** submit control and
  press **Y** to send the form and gain access.
- Portals that use a plain link to connect work via the in-page links.
- Session cookies set by a page are sent back only to the host that set them,
  never to a redirect target on another host, and cookies marked `Secure` go
  out over HTTPS only. A `Secure` cookie is only accepted from an HTTPS page
  and cannot be replaced over plain HTTP; a cookie named `__Secure-` or
  `__Host-` is accepted only with the `Secure` mark. A link or form on another
  site gets fewer cookies along: those marked `SameSite=Strict` never, all others
  only when a link is opened, not when a form is posted, unless they are marked
  `SameSite=None` and `Secure`. The browser keeps up to
  eight cookies of one host, in RAM only. The plain-HTTP portal check carries no
  cookies at all.

Supported portal forms are limited to a submit button plus optional checkboxes
(terms acceptance). Portals that need typed input (voucher, e-mail) or that build
their form with JavaScript are not supported.

## Local HTML files

In the file explorer (**Files**), opening a `.html` or `.htm` file renders it with
the same reader engine: tags are stripped and the readable text is shown
scrollable. In-page links and accept-style forms are interactive, selected with
**4 / 6** and activated with **Y**, just like a remote page.

## Limitations

The browser renders text only. It does not run JavaScript or apply CSS, and it
does not handle media. Accept-style forms (checkboxes plus a submit button) are
interactive; forms that need typed input (search boxes, e-mail, passwords) are
not. A form is sent the way it declares: `method="get"` loads the form target
with the fields as its query, otherwise the fields are posted. Pages that build
their content with JavaScript show only their summary card or a "no readable
content" notice. Non-text responses show a content-type notice; plain-text
responses are shown as text with their line breaks joined. Pages in UTF-8,
ISO-8859-1 or windows-1252 are read correctly; characters the display font
cannot show appear as `?`. Very large pages are scanned up to a fixed limit and
then shortened, with a note at the end.
