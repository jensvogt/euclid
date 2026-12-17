// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

// C++ includes
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

// Boost includes
#include <boost/program_options.hpp>

// Euclid includes
#include <euclid/cli/help/CliCompletion.h>

namespace Euclid::CLI {

    /**
     * @brief Maximum line width of all help output: the wrapped action descriptions and the option
     * tables boost::program_options prints, which would otherwise wrap at its default of 80.
     */
    constexpr unsigned kHelpLineLength = 160;

    /**
     * @brief Checks whether the action arguments are asking for help rather than
     * providing real option values, e.g. "euclid-cli access login help".
     *
     * @par
     * Tab completion asks the same question in the same place. An action answers it before it
     * parses its arguments, authenticates or calls anything, which is what lets a keystroke ask
     * every action what options it takes without a round trip or a credential - see
     * Completion::kOptionsToken.
     *
     * @param args action arguments
     * @return true if the first argument is "help", "--help", "-h" or the completion token
     */
    [[nodiscard]]
    inline bool IsHelpRequest(const std::vector<std::string> &args) {
        return !args.empty() && (args.front() == "help" || args.front() == "--help" || args.front() == "-h"
                                 || args.front() == Completion::kOptionsToken);
    }

    /**
     * @brief Word-wraps text to a maximum line width, indenting every line with the given prefix.
     *
     * @param text text to wrap
     * @param indent string prepended to every output line
     * @param maxWidth maximum total line width, including the indent
     * @return the wrapped, indented text
     */
    [[nodiscard]]
    inline std::string WrapText(const std::string &text, const std::string &indent, const std::size_t maxWidth = kHelpLineLength) {
        const std::size_t width = maxWidth > indent.size() ? maxWidth - indent.size() : maxWidth;
        std::istringstream words(text);
        std::string word, line, result;
        while (words >> word) {
            if (!line.empty() && line.size() + 1 + word.size() > width) {
                result += indent + line + "\n";
                line.clear();
            }
            if (!line.empty()) {
                line += ' ';
            }
            line += word;
        }
        if (!line.empty()) {
            result += indent + line + "\n";
        }
        return result;
    }

    /**
     * @brief Prints a man-page style description of a single action and its options.
     *
     * @param module module name, e.g. "access"
     * @param action action name, e.g. "login"
     * @param synopsis one-line summary of the action's options, e.g. "--user <user> --password <password>"
     * @param description longer prose description of what the action does
     * @param options the action's option descriptions
     * @return 0, so callers can `return PrintActionHelp(...);`
     */
    inline int PrintActionHelp(const std::string &module, const std::string &action, const std::string &synopsis, const std::string &description, const boost::program_options::options_description &options) {

        // Completing rather than explaining. Every action funnels through here with the options it
        // just built, so this one branch gives tab completion every option of every action without
        // any of them knowing it exists.
        if (auto *sink = Completion::OptionSink()) {
            for (const auto &option: options.options()) {
                sink->push_back("--" + option->long_name());
            }
            return 0;
        }

        std::cout << "NAME\n"
                << "    " << module << " " << action << "\n\n"
                << "SYNOPSIS\n"
                << WrapText("euclid-cli " + module + " " + action + " " + synopsis, "    ") << "\n"
                << "DESCRIPTION\n"
                << WrapText(description, "    ") << std::endl;

        // Left out entirely for an action that takes no options, rather than printed as a caption
        // with nothing under it - which reads like the options failed to be listed.
        if (!options.options().empty()) {
            std::cout << "\n" << options << std::endl;
        }
        return 0;
    }

    /**
     * @brief Prints the list of actions available for a module, e.g. "euclid-cli access help".
     *
     * @param module module name, e.g. "access"
     * @param actions list of (action name, one-line description) pairs
     * @return 0, so callers can `return PrintModuleHelp(...);`
     */
    inline int PrintModuleHelp(const std::string &module, const std::vector<std::pair<std::string, std::string> > &actions) {
        std::cout << "Usage: euclid-cli " << module << " <action> [options...]\n"
                << "       euclid-cli " << module << " <action> help   (show help for a single action)\n\n"
                << "Available " << module << " actions:\n";
        for (const auto &[name, summary]: actions) {
            std::cout << "    " << name << "\n        " << summary << "\n";
        }
        std::cout << std::endl;
        return 0;
    }

}// namespace Euclid::CLI