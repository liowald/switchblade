// Part of ai_selection_linux_test.c. Keep a second occurrence of the selected
// text in the prefix. The trailing a + combining mark uses two AT-SPI offsets.
#pragma once
#define SLICE_LEFT "🪄" VIEW_SRC "·"
#define SLICE_RIGHT "a\xcc\x88🌱"

static int slice_reply(sd_bus_message *m, const char *method, int s, bool applied) {
    int start = s == SLICE_START ? 0 : 9;
    int selected = applied ? 8 : 7;
    int len = s == SLICE_LONG ? 600 : start + selected + (s == SLICE_END ? 0 : 3);
    if (applied && s == SLICE_NEW_SELECTION && fixture->caret_reads && !strcmp(method, "GetNSelections"))
        return sd_bus_reply_method_return(m, "i", 1);
    if (!strcmp(method, "GetSelection")) {
        int index;
        assert(sd_bus_message_read(m, "i", &index) > 0 && !index);
        if (applied && s == SLICE_NEW_SELECTION) return sd_bus_reply_method_return(m, "ii", 1, 3);
        assert(!applied);
        if (s == SLICE_MOVE && fixture->scans > 1) --start;
        fixture->ranges++;
        return sd_bus_reply_method_return(m, "ii", start, start + selected);
    }
    if (!strcmp(method, "Get")) {
        const char *iface, *property;
        assert(sd_bus_message_read(m, "ss", &iface, &property) > 0);
        if (!strcmp(property, "CharacterCount"))
            return sd_bus_reply_method_return(m, "v", "i", len - (applied && s == SLICE_TRUNCATED));
        if (!strcmp(property, "CaretOffset")) {
            assert(applied);
            bool moved = ++fixture->caret_reads > 1 && s == SLICE_CARET_MOVED;
            return sd_bus_reply_method_return(m, "v", "i", moved ? 1 : len);
        }
        assert(sd_bus_message_rewind(m, true) >= 0);
        return 0;
    }
    if (!strcmp(method, "GetActions")) {
        assert(!fixture->anchored);
        if (s == SLICE_HISTORY || s == SLICE_REDO || (s == SLICE_LATE_UNDO && fixture->whole_reads == 4))
            return sd_bus_reply_method_return(m, "a(sss)", 3u, "text.clear", "", "", "selection.delete", "", "",
                                              s == SLICE_REDO ? "text.redo" : "text.undo", "", "");
        return 0;
    }
    if (!strcmp(method, "GetAttributeRun")) {
        int offset, defaults;
        assert(!fixture->anchored && sd_bus_message_read(m, "ib", &offset, &defaults) > 0);
        if (defaults) {
            assert(!offset);
            return sd_bus_reply_method_return(m, "a{ss}ii", 2u, "editable", "true", "invisible", "false", 0, len);
        }
        assert(offset >= 0 && offset < len);
        if (s == SLICE_LONG || s == SLICE_HISTORY || s == SLICE_REDO)
            assert(offset >= start && offset < start + selected);
        if (offset == 1 && (s == SLICE_HIDDEN || (s == SLICE_LATE_TAG && fixture->whole_reads >= 3)))
            return sd_bus_reply_method_return(m, "a{ss}ii", 1u, "invisible", "true", 1, 2);
        return sd_bus_reply_method_return(m, "a{ss}ii", 0u, 0, 0);
    }
    if (!strcmp(method, "GetText")) {
        int a, b;
        assert(!fixture->anchored && sd_bus_message_read(m, "ii", &a, &b) > 0);
        fixture->reads++;
        if (!applied && a == start && b == start + selected) {
            fixture->source_reads++;
            return sd_bus_reply_method_return(m, "s", VIEW_SRC);
        }
        assert(a == 0 && b == len && s != SLICE_HISTORY && s != SLICE_REDO && s != SLICE_LONG && s != SLICE_HIDDEN);
        if (applied) {
            fixture->post_reads++;
            assert(s != SLICE_LOST_FOCUS && s != SLICE_TRUNCATED);
            if (s == SLICE_WRONG_RECEIPT) return sd_bus_reply_method_return(m, "s", SLICE_LEFT VIEW_DST "a\xcc\x88🌲");
            return sd_bus_reply_method_return(m, "s", s == SLICE_START ? VIEW_DST SLICE_RIGHT :
                                               s == SLICE_END ? SLICE_LEFT VIEW_DST : SLICE_LEFT VIEW_DST SLICE_RIGHT);
        }
        fixture->whole_reads++;
        if (s == SLICE_DISAGREE) return sd_bus_reply_method_return(m, "s", SLICE_LEFT "Brème\n🦊" SLICE_RIGHT);
        if (s == SLICE_SHORT) return sd_bus_reply_method_return(m, "s", SLICE_LEFT VIEW_SRC "a\xcc\x88");
        if (s == SLICE_PREFIX) return sd_bus_reply_method_return(m, "s", "🔭" VIEW_SRC "·" VIEW_SRC SLICE_RIGHT);
        if (s == SLICE_SUFFIX || (s == SLICE_LATE_CHANGE && fixture->whole_reads == 4))
            return sd_bus_reply_method_return(m, "s", SLICE_LEFT VIEW_SRC "a\xcc\x88🌲");
        return sd_bus_reply_method_return(m, "s", s == SLICE_START ? VIEW_SRC SLICE_RIGHT :
                                           s == SLICE_END ? SLICE_LEFT VIEW_SRC : SLICE_LEFT VIEW_SRC SLICE_RIGHT);
    }
    if (!strcmp(method, "SetCaretOffset")) {
        int offset;
        assert(applied && !strcmp(sd_bus_message_get_interface(m), "org.a11y.atspi.Text"));
        assert(!strcmp(sd_bus_message_get_path(m), FIELD) && sd_bus_message_read(m, "i", &offset) > 0);
        assert(offset == start + selected && ++fixture->caret_moves == 1);
        return sd_bus_reply_method_return(m, "b", s != SLICE_CARET_DENIED);
    }
    if (!strcmp(method, "SetTextContents")) {
        const char *text;
        assert(!applied && !strcmp(sd_bus_message_get_path(m), FIELD) && sd_bus_message_read(m, "s", &text) > 0);
        assert((s >= SLICE && s <= SLICE_NEW_SELECTION) ||
               s == SLICE_WRONG_RECEIPT || s == SLICE_LOST_FOCUS || s == SLICE_TRUNCATED);
        assert(!strcmp(text, s == SLICE_START ? VIEW_DST SLICE_RIGHT :
                             s == SLICE_END ? SLICE_LEFT VIEW_DST : SLICE_LEFT VIEW_DST SLICE_RIGHT));
        fixture->writes++;
        fixture->applied = 1;
        return sd_bus_reply_method_return(m, "b", true);
    }
    return 0;
}
