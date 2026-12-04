// source/tests/integration/match_or.apex
// Implementation of Multi-Pattern Match Case Tests for Apex language
// https://github.com/is-nobody/apex-lang
// MIT license

import os

// helper: compares two values and reports mismatch with context
function assert_equal(actual, expected, name)
    if actual != expected
        os.output("[ERROR] {name}: got {actual}, expected {expected}")

// test: first alternative of an 'or' case matches
function match_or_first()
    variable = 404
    result = ""
    match variable
        case 404 or 402
            result = "client_error"
        case 500
            result = "server_error"
        case
            result = "other"
    assert_equal(result, "client_error", "or first (404)")

// test: later alternative of an 'or' case matches
function match_or_later()
    variable = 402
    result = ""
    match variable
        case 404 or 402
            result = "client_error"
        case 500
            result = "server_error"
        case
            result = "other"
    assert_equal(result, "client_error", "or later (402)")

// test: single-pattern case still reachable after an 'or' case
function match_or_other_case()
    variable = 500
    result = ""
    match variable
        case 404 or 402
            result = "client_error"
        case 500
            result = "server_error"
        case
            result = "other"
    assert_equal(result, "server_error", "or then plain case (500)")

// test: default runs when no alternative matches
function match_or_default()
    variable = 301
    result = ""
    match variable
        case 404 or 402
            result = "client_error"
        case 500
            result = "server_error"
        case
            result = "other"
    assert_equal(result, "other", "or default (301)")

// test: three alternatives in one case
function match_or_three()
    variable = 2
    result = ""
    match variable
        case 1 or 2 or 3
            result = "low"
        case 4
            result = "high"
        case
            result = "other"
    assert_equal(result, "low", "or three (2)")

// test: negative numbers as alternatives
function match_or_negative()
    variable = -5
    result = ""
    match variable
        case -1 or -5
            result = "negative"
        case 1
            result = "positive"
        case
            result = "other"
    assert_equal(result, "negative", "or negative (-5)")

// test: string alternatives
function match_or_strings()
    command = "quit"
    result = ""
    match command
        case "quit" or "exit"
            result = "bye"
        case "start"
            result = "go"
        case
            result = "other"
    assert_equal(result, "bye", "or strings (quit)")

// test: second string alternative matches
function match_or_strings_second()
    command = "exit"
    result = ""
    match command
        case "quit" or "exit"
            result = "bye"
        case "start"
            result = "go"
        case
            result = "other"
    assert_equal(result, "bye", "or strings second (exit)")

// test: boolean alternatives
function match_or_bools()
    variable = false
    result = ""
    match variable
        case true or false
            result = "bool"
        case
            result = "other"
    assert_equal(result, "bool", "or bools (false)")

// test: none subject only accepts none patterns
function match_or_none()
    variable = none
    result = ""
    match variable
        case none
            result = "empty"
        case
            result = "other"
    assert_equal(result, "empty", "or none (none)")

// test: mixed-width cases, only some use 'or'
function match_or_mixed()
    variable = 7
    result = ""
    match variable
        case 1
            result = "one"
        case 2 or 4 or 6
            result = "even"
        case 3 or 5 or 7
            result = "odd"
        case
            result = "other"
    assert_equal(result, "odd", "or mixed (7)")

// test: fractional number alternatives
function match_or_fractional()
    variable = 0.5
    result = ""
    match variable
        case 0.25 or 0.5
            result = "half"
        case 1.5
            result = "one_half"
        case
            result = "other"
    assert_equal(result, "half", "or fractional (0.5)")

// test: dense integers with 'or' still take the jump table path
function match_or_dense()
    variable = 4
    result = ""
    match variable
        case 1 or 2
            result = "low"
        case 3
            result = "mid"
        case 4
            result = "high"
        case
            result = "other"
    assert_equal(result, "high", "or dense (4)")

// test: 'or' alternatives with a single case body run exactly once
function match_or_body_once()
    counter = 0
    match 2
        case 1 or 2 or 3
            counter = counter + 1
        case
            counter = counter + 10
    assert_equal(counter, 1, "or body once (2)")

// test: 'or' case inside a for loop
function match_or_in_loop()
    total = ""
    for i = 1, 5
        match i
            case 1 or 2 or 3
                total = "{total}l"
            case 4 or 5
                total = "{total}h"
    assert_equal(total, "lllhh", "or in loop")

// test: case with 'or' where earlier case wins on duplicates across cases
function match_or_priority()
    variable = 2
    result = ""
    match variable
        case 2
            result = "first"
        case 2 or 3
            result = "second"
        case
            result = "other"
    assert_equal(result, "first", "or priority (2)")

// execute all match/case "or" test cases
match_or_first()
match_or_later()
match_or_other_case()
match_or_default()
match_or_three()
match_or_negative()
match_or_strings()
match_or_strings_second()
match_or_bools()
match_or_none()
match_or_mixed()
match_or_fractional()
match_or_dense()
match_or_body_once()
match_or_in_loop()
match_or_priority()

// report completion of match/case tests
os.output("[PASS] integration/match_or.apex")