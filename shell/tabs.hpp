// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <borealis.hpp>
#include <engine.hpp>

brls::View* createConsolesTab(chiharu::Engine& engine);
brls::View* createSettingsTab();

// A vertical, scrollable list of cells with the sidebar's padding, the
// standard look of a settings page.
inline brls::Box* addScrollingList(brls::ScrollingFrame* frame)
{
    auto style = brls::getStyle();
    auto* list = new brls::Box(brls::Axis::COLUMN);
    list->setAlignItems(brls::AlignItems::STRETCH);
    list->setPadding(style["brls/sidebar/padding_top"], style["brls/sidebar/padding_right"],
        style["brls/sidebar/padding_bottom"], style["brls/sidebar/padding_left"]);
    frame->setContentView(list);
    return list;
}
