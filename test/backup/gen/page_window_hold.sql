-- Spec 090 PR 4c: row_window_hold.sql on PAGE-compressed tables (row_window.sql says what each holds).
:setvar WINDOW page_window
:setvar WINDOW_COMPRESSION PAGE
:r $(GEN)/row_window_hold.sql
