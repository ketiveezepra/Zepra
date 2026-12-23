#pragma once

// Inline Top Navigation rendering logic
// Matches exactly to Figma design reference (Image 5)

// Where each tab was drawn in the last frame (the tab menu, middle-click and
// the wheel find the tab under the pointer from it)
struct TabHitRect {
    int id;
    float x, y, w, h;
};
static std::vector<TabHitRect> g_tabRects;
static NXRender::Rect g_tabStripRect;   // the row the tabs and the + button take

/// The id of the tab drawn under the point, or 0
static int tabAt(float mx, float my) {
    for (const TabHitRect& r : g_tabRects) {
        if (mx >= r.x && mx < r.x + r.w && my >= r.y && my < r.y + r.h) return r.id;
    }
    return 0;
}

inline void renderTopBar() {
    float barX = 0;
    float barWidth = g_width;
    float topBarHeight = TOPBAR_HEIGHT; 
    
    // Background gradient similar to the ambient top space in Figma (smooth purple/pink)
    // The main body has a gradient, so we use a translucent matching top bar.
    gfx::gradient(barX, 0, barWidth, topBarHeight, 0xD4ABC6, 0xC8A8D0);
    // Draw a subtle bottom separator (or maybe not, Figma looks very clean without it)
    // gfx::rect(barX, topBarHeight - 1, barWidth, 1, 0xFFFFFF, 40);
    
    float y = topBarRowY();
    // Left edge of the content starts after the vertical sidebar
    float leftX = g_leftSidebarVisible ? LEFT_SIDEBAR_WIDTH + 16 : 16;
    
    // === LEFT: Back, forward, reload, home ===
    leftX = renderToolbarLeft(leftX, y);
    
    // === TABS START ===
    float tabStartX = leftX;
    float maxAvailableW = barWidth - (kToolbarRightWidth + 24) - tabStartX - 48; // Reserve space for + button
    
    int totalTabs = g_tabs.size();
    float inactiveTabW = 140.0f;
    float activeTabW = std::max(240.0f, maxAvailableW * 0.4f);
    if (activeTabW > 600.0f) activeTabW = 600.0f;
    
    float totalRequiredW = activeTabW + std::max(0, totalTabs - 1) * (inactiveTabW + 12);
    if (totalRequiredW > maxAvailableW) {
        float minRequiredW = activeTabW + std::max(0, totalTabs - 1) * (40.0f + 12);
        if (minRequiredW <= maxAvailableW) {
            inactiveTabW = (maxAvailableW - activeTabW - std::max(0, totalTabs - 1) * 12) / std::max(1, totalTabs - 1);
        } else {
            inactiveTabW = 40.0f;
        }
    }
    
    float scrollOffset = 0.0f;
    totalRequiredW = activeTabW + std::max(0, totalTabs - 1) * (inactiveTabW + 12);
    if (totalRequiredW > maxAvailableW) {
        float activeLeft = 0;
        for (const Tab& tab : g_tabs) {
            if (tab.id == g_activeTabId) break;
            activeLeft += inactiveTabW + 12;
        }
        if (activeLeft + activeTabW > maxAvailableW) {
            scrollOffset = (activeLeft + activeTabW) - maxAvailableW;
        }
    }
    
    leftX = tabStartX - scrollOffset;
    g_tabRects.clear();
    g_tabStripRect = NXRender::Rect(tabStartX, y - 4, maxAvailableW + 48, 36);
    
    for (const Tab& tab : g_tabs) {
        bool tActive = (tab.id == g_activeTabId);
        float tabW = tActive ? activeTabW : inactiveTabW;
        
        // Skip rendering if completely out of bounds (simulating scroll clipping)
        if (leftX + tabW < tabStartX) {
            leftX += tabW + 12;
            continue;
        }
        if (leftX > tabStartX + maxAvailableW) {
            leftX += tabW + 12;
            continue;
        }
        
        float drawX = std::max(tabStartX, leftX);
        float drawW = std::min(tabW - (drawX - leftX), (tabStartX + maxAvailableW) - drawX);
        if (drawW < 40) { // Too small to meaningfully render
            leftX += tabW + 12;
            continue; 
        }
        
        g_tabRects.push_back({tab.id, drawX, y - 4, drawW, 36});
        bool tHover = hit(leftX, y - 4, tabW, 36);
        
        if (tHover) g_uiHoverHand = true;

        // Figma shows translucent pill backgrounds for tabs
        uint8_t alpha = tActive ? 80 : (tHover ? 100 : 40);
        gfx::rrect(leftX, y - 4, tabW, 36, 18, 0xFFFFFF, alpha); 
        
        // Tab Text / URL Input
        std::string tTitle = tab.title;
        if (tTitle.empty()) tTitle = "New Tab";
        
        bool showPlaceholder = false;
        if (tActive && g_addressFocused) {
            if (g_addressInput.empty()) {
                tTitle = "Search with " + UD::searchEngineById(g_settings.searchEngine).name + " or enter address";
                showPlaceholder = true;
            } else {
                tTitle = g_addressInput;
            }
        } else if (tActive) {
            if (tab.url.empty() || tab.url == "zepra://start") {
                tTitle = "Search with " + UD::searchEngineById(g_settings.searchEngine).name + " or enter address";
                showPlaceholder = true;
            } else {
                tTitle = tab.url;
            }
        }
        
        // Determine if we should show the close button
        bool showClose = false;
        if (tActive) {
            showClose = true;
        } else if (totalTabs <= 5 && tHover) {
            showClose = true;
        }
        
        // Limit string to fit tab width (prevent underflow crash)
        // If close button is hidden, we have extra room for text
        // We subtract another 28 for the favicon
        float textAvailableW = showClose ? drawW - 28 - 28 : drawW - 8 - 28;
        if (textAvailableW < 0) textAvailableW = 0;
        int maxChars = std::max(2, (int)(textAvailableW / 8.0f));
        if (tTitle.length() > (size_t)maxChars) {
            tTitle = tTitle.substr(0, maxChars - 2) + "..";
        }
        
        // Only draw elements if we actually have room for them
        if (drawW > 30) {
            uint32_t textColor = showPlaceholder ? 0x888888 : 0xFFFFFF; // Ghost text if placeholder
            
            // The site icon: a lock on https, a warning on http. On the
            // active tab it opens the site panel (connection, cookies, permissions).
            bool web = tab.url.rfind("http://", 0) == 0 || tab.url.rfind("https://", 0) == 0;
            if (tActive && web && !(g_addressFocused && !g_addressInput.empty() && g_addressInput != tab.url)) {
                bool over = chromeButton(drawX + 4, y - 2, 32, 32, []() {
                    g_leftSidebarVisible = true;
                    togglePanel(SidebarPanel::SiteInfo);
                });
                if (over || g_activeSidebarPanel == SidebarPanel::SiteInfo) gfx::circle(drawX + 20, y + 14, 13, 0xFFFFFF, 70);
                if (tab.url.rfind("https://", 0) == 0 && certStateOf(tab.url) != 0) {
                    // lock: shackle and body
                    gfx::rrect(drawX + 15, y + 6, 10, 10, 5, 0xFFFFFF);
                    gfx::rrect(drawX + 17, y + 8, 6, 8, 3, 0x9B6FC9);
                    gfx::rrect(drawX + 13, y + 12, 14, 10, 2, 0xFFFFFF);
                } else {
                    gfx::circle(drawX + 20, y + 14, 8, 0xE11D48);
                    gfx::rect(drawX + 19, y + 9, 2, 6, 0xFFFFFF);
                    gfx::rect(drawX + 19, y + 17, 2, 2, 0xFFFFFF);
                }
            } else {
                std::string iconName = (tab.url.empty() || tab.url == "zepra://start") ? "zepra.svg" : "globe.svg";
                svg(iconName, drawX + 12, y + 6, 16, 0xEEEEEE);
            }
            
            float textX = drawX + 36;
            if (tActive) g_addressPill = NXRender::Rect(drawX, y - 4, drawW, 36);
            if (tActive && g_addressFocused && !showPlaceholder) {
                // The edited address: caret, selection, completion (address_bar.hpp)
                paintAddressText(textX, y + 15, std::max(0.0f, textAvailableW - 8), textColor);
            } else {
                text(tTitle, textX, y + 15, textColor, 13.0f);
                if (tActive && g_addressFocused && (g_cursorBlink / 30) % 2 == 0) {
                    g_addressTextX = textX;
                    gfx::rect(textX, y + 6, 2, 16, 0xFFFFFF);
                }
            }
        }
        
        // Inner close button pill (attached to the right side of the tab)
        if (showClose) {
            float closePillX = leftX + tabW - 32;
            if (closePillX >= tabStartX && closePillX + 24 <= tabStartX + maxAvailableW) {
                bool cHover = hit(closePillX, y, 24, 24);
                if (cHover) {
                    gfx::circle(closePillX + 12, y + 14, 12, 0xFFFFFF, 120);
                    g_uiHoverHand = true;
                } else {
                    gfx::circle(closePillX + 12, y + 14, 12, 0xFFFFFF, 60);
                }
                svg("close.svg", closePillX + 4, y + 6, 16, 0x333333);
            }
        }
        
        leftX += tabW + 12;
    }
    
    // Plus button tab (small pill)
    if (leftX >= tabStartX && leftX <= tabStartX + maxAvailableW + 48) {
        bool nHover = hit(leftX, y - 2, 32, 32);
        if (nHover) {
            gfx::rrect(leftX, y - 4, 40, 36, 18, 0xFFFFFF, 100);
            g_uiHoverHand = true;
        } else {
            gfx::rrect(leftX, y - 4, 40, 36, 18, 0xFFFFFF, 50);
        }
        svg("plus.svg", leftX + 8, y + 2, 24, 0xFFFFFF);
    }
    
    // === FAR RIGHT: bookmark star, downloads, settings ===
    renderToolbarRight(y);

    // === LOWER ROW: bookmarks bar ===
    renderBookmarksBar();
}

// Forward declarations for actions called by the click handler
extern void onCloseTab(int tabId);
extern void onSelectTab(int tabId);
extern void onNewTab();

inline bool handleTopBarClick(float mx, float my) {
    if (my >= chromeBottom()) return false; // Not in top bar

    float y = topBarRowY();
    // The toolbar buttons are chrome regions (browser_panels.hpp); the tabs start after them
    float leftX = (g_leftSidebarVisible ? LEFT_SIDEBAR_WIDTH + 16 : 16) + 3 * 32 + 40;

    // 2. Tabs Hit Handling
    float tabStartX = leftX;
    float maxAvailableW = g_width - (kToolbarRightWidth + 24) - tabStartX - 48; // Reserve space for + button
    
    int totalTabs = g_tabs.size();
    float inactiveTabW = 140.0f;
    float activeTabW = std::max(240.0f, maxAvailableW * 0.4f);
    if (activeTabW > 600.0f) activeTabW = 600.0f;
    
    float totalRequiredW = activeTabW + std::max(0, totalTabs - 1) * (inactiveTabW + 12);
    if (totalRequiredW > maxAvailableW) {
        float minRequiredW = activeTabW + std::max(0, totalTabs - 1) * 52.0f; // 40 + 12
        if (minRequiredW <= maxAvailableW) {
            inactiveTabW = (maxAvailableW - activeTabW - std::max(0, totalTabs - 1) * 12) / std::max(1, totalTabs - 1);
        } else {
            inactiveTabW = 40.0f;
        }
    }
    
    float scrollOffset = 0.0f;
    totalRequiredW = activeTabW + std::max(0, totalTabs - 1) * (inactiveTabW + 12);
    if (totalRequiredW > maxAvailableW) {
        float activeLeft = 0;
        for (const Tab& tab : g_tabs) {
            if (tab.id == g_activeTabId) break;
            activeLeft += inactiveTabW + 12;
        }
        if (activeLeft + activeTabW > maxAvailableW) {
            scrollOffset = (activeLeft + activeTabW) - maxAvailableW;
        }
    }
    
    leftX = tabStartX - scrollOffset;
    
    for (const Tab& tab : g_tabs) {
        bool tActive = (tab.id == g_activeTabId);
        float tabW = tActive ? activeTabW : inactiveTabW;
        
        if (leftX + tabW >= tabStartX && leftX <= tabStartX + maxAvailableW) {
            bool showClose = false;
            if (tActive) {
                showClose = true;
            } else if (totalTabs <= 5) {
                showClose = true;
            }

            // Check Close button
            if (showClose) {
                float closePillX = leftX + tabW - 32;
                if (closePillX >= tabStartX && closePillX + 24 <= tabStartX + maxAvailableW) {
                    if (mx >= closePillX && mx <= closePillX + 24 && my >= y && my <= y + 24) {
                        onCloseTab(tab.id);
                        return true;
                    }
                }
            }
            
            // Tab select / URL focus
            if (mx >= std::max(tabStartX, leftX) && mx <= std::min(tabStartX + maxAvailableW, leftX + tabW) && my >= y - 4 && my <= y + 36) {
                if (tActive) {
                    // The first click selects the whole address; later clicks place the caret
                    if (!g_addressFocused) focusAddressBar();
                    else clickAddressText(mx, g_mouseModifiers.shift);
                } else {
                    onSelectTab(tab.id);
                }
                return true;
            }
        }
        leftX += tabW + 12;
    }
    
    // 3. New Tab Button Hit Handling
    if (leftX >= tabStartX && leftX <= tabStartX + maxAvailableW + 48) {
        if (mx >= leftX && mx <= leftX + 40 && my >= y - 4 && my <= y + 32) {
            onNewTab();
            return true;
        }
    }

    return true; // Consumed
}

