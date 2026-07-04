# wf-tab-group

Compiz-style window tabbing for Wayfire.

Press the toggle key (default `Super+Alt+G`) on a window: every window it
overlaps shrinks into a horizontal bar of live thumbnails along the top edge
of the window, just like the tab bar of the original Compiz group plugin.

- The tab bar follows the window 1:1 while you drag it.
- The hidden windows travel with the group, so switching tabs reveals them
  at the group's current location.
- Click a thumbnail (default `Left click`) to switch tabs with a smooth
  animation.
- Thumbnails are kept in a dedicated overlay scene node in front of the
  workspace layer, so they always stay on top and can never fall behind
  other windows.
- Press the toggle key again to dissolve the group and restore all windows
  to full size.

## Build

```
meson setup build
ninja -C build
sudo ninja -C build install
```

Then enable the `group` plugin in your Wayfire config.

## Options (section `[group]`)

| option        | default             | description                                |
|---------------|---------------------|--------------------------------------------|
| `toggle`      | `<super> <alt> KEY_G` | create / dissolve a tab group            |
| `click`       | `BTN_LEFT`          | button to click a tab thumbnail            |
| `tab_height`  | `80`                | thumbnail height in pixels                 |
| `tab_spacing` | `8`                 | gap between thumbnails                     |
| `tab_margin`  | `8`                 | gap between the bar and the window edge    |
| `duration`    | `300ms`             | animation duration                         |
