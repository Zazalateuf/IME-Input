# 1.1.0
- Update to Geode v6.0.0 and Geometry Dash 2.2091
- Build with C++23, explicit includes in the public header
- Window procedure hook now picks the ANSI or Unicode variant of the window, and is re-installed if the window is recreated
- Fix a possible crash when no composition data was available
- Committed text and a new composition in the same IME message are both handled
- Composition and candidate lists are cleared when they end
- Delegates can now be destroyed from inside their own callbacks
