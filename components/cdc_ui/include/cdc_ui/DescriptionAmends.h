/**
 * \file DescriptionAmends.h
 * \brief Amendments to the default description of a layer, bound to the
 *        layer and applied each time it is described: how a plugin amends
 *        the description of its own view.
 */

#pragma once

#include "cdc_ui/DescribeSink.h"

#include <cstddef>
#include <cstdint>

namespace cdc::ui {

class IView;

/**
 * \brief Rules that amend the default description of one layer (its
 *        describe()): replace, drop or spell a field or a body line, replace
 *        the whole body, add an alt text.
 *
 * The rules apply to the description as the layer reports it at that
 * moment, so the description follows the screen. A body line is addressed
 * by its index among the body lines of the FULL description: the lines of
 * every text() of the layer in order, split as describeLines() splits them
 * (bodyLines()), counted from 0. In FOCUS, where a layer reports only some
 * lines, a line is matched to its FULL index by its text. A rule whose field
 * or line the layer does not report applies to nothing, except that in FULL
 * a replaced or spelled title, value or body and the alt text go out also
 * when the layer reports none.
 */
class DescriptionAmends {
public:
    /// Rules kept per layer.
    static constexpr uint8_t MAX_RULES = 12;
    /// Bytes of the rules' strings, terminators included.
    static constexpr size_t STRING_CAP = 768;
    /// Line index for the parts that are no body line.
    static constexpr uint16_t NO_LINE = 0xFFFF;

    /** \brief What a rule amends. */
    enum class Part : uint8_t {
        TITLE,  ///< The title.
        VALUE,  ///< The value: entered text, a slider value.
        TEXT,   ///< The whole body: every text() of the layer.
        LINE,   ///< One body line.
        ALT,    ///< Alt text of a graphic: goes out after the body in FULL, and in FOCUS
                ///< when the commit that bound it changed it.
    };

    /** \brief What a rule does to its part. */
    enum class Op : uint8_t {
        REPLACE,  ///< Its text goes out in place of the part.
        DROP,     ///< The part is left out.
        SPELL,    ///< Its text, or the part when it has none, goes out spelled.
    };

    /** \brief Outcome of set(). */
    enum class SetResult : uint8_t {
        OK,       ///< The rule is set.
        INVALID,  ///< The rule is not valid; the rules are unchanged.
        FULL,     ///< The rules or their strings are full; the rules are unchanged.
    };

    /**
     * \brief Sets the rule of a part, replacing an earlier rule of the same
     *        part and line.
     * \param part What the rule amends.
     * \param line Body line index for Part::LINE, else ignored.
     * \param op What the rule does: TEXT and ALT take REPLACE and DROP only.
     * \param text CP437 replacement or characters to spell; nullptr or ""
     *        for none. REPLACE needs it for TEXT and ALT.
     * \param label SPELL: CP437 name of the spelled value, nullptr or "" for none.
     * \param group SPELL: characters per spelled group, 0 for one group.
     * \param mode SPELL: how letters are read.
     */
    SetResult set(Part part, uint16_t line, Op op, const char* text, const char* label, uint8_t group,
                  SpellMode mode);

    /** \brief Drops every rule and wipes their strings. */
    void clear();

    bool empty() const { return count_ == 0; }

    /** \brief Reports \p view: its describe() with the rules applied. */
    void describe(const IView& view, IDescribeSink& sink, DescribeDetail detail) const;

    /**
     * \brief Appends the body text of one text() to \p out as line-numbered:
     *        its lines, each ending in '\n'.
     * \param len Bytes in \p out before the call.
     * \return Bytes in \p out after the call; \p out stays terminated, text
     *         that does not fit is cut at a line end.
     */
    static size_t bodyLines(char* out, size_t cap, size_t len, const char* text);

private:
    friend class AmendSink;
    friend class AmendedDescriptions;

    /** \brief The alt text a REPLACE rule gives, nullptr for none. */
    const char* altText() const;

    /// Rule strings as offsets into strings_ plus one, 0 for none.
    struct Rule {
        Part part;
        Op op;
        SpellMode mode;
        uint8_t group;
        uint16_t line;
        uint16_t text;
        uint16_t label;
    };

    const Rule* find(Part part, uint16_t line) const;
    const char* str(uint16_t ref) const { return ref ? strings_ + ref - 1 : nullptr; }
    bool hasLineRules() const;
    /// Rebuilds the strings without the rule at \p drop, then removes it.
    void remove(size_t drop);
    uint16_t copy(const char* s);

    Rule rules_[MAX_RULES] = {};
    char strings_[STRING_CAP] = {};
    size_t count_ = 0;
    size_t used_ = 0;
    bool altChanged_ = false;  ///< Binding the rules changed the alt text of their layer.
};

/**
 * \brief Amendments bound to layers. ViewStack drops the binding of a layer
 *        when it enters or leaves the stack (forget()). Every call runs with
 *        the ViewStack mutex held.
 */
class AmendedDescriptions {
public:
    /// Layers with a binding; binding one more replaces the oldest.
    static constexpr uint8_t SLOTS = 4;

    /**
     * \brief Binds a copy of \p amends to \p view; empty amends unbind it.
     *        The copy reports its alt text in FOCUS when it differs from the
     *        alt text of the binding it replaces.
     */
    static void bind(const IView* view, const DescriptionAmends& amends);

    /** \brief Drops and wipes the binding of \p view. */
    static void forget(const IView* view);

    /** \brief The amendments bound to \p view, nullptr for none. */
    static const DescriptionAmends* find(const IView* view);
};

/**
 * \brief Reports \p view: with its bound amendments (AmendedDescriptions),
 *        else its describe(). Every description of a layer for speech output
 *        and the agent debug interface goes through it.
 */
void describeView(const IView& view, IDescribeSink& sink, DescribeDetail detail);

}  // namespace cdc::ui
