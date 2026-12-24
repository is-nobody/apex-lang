// source/vscode/extension.ts
// Implementation of VS Code extension for Sinter language
// https://github.com/is-nobody/sinter-language
// MIT license

import * as vscode from 'vscode';  // `npx @vscode/vsce package` for build .vsix

// documentation strings for standard library modules
const libDocs: Record<string, string> = {
    'os': 'OS library.',
    'sys': 'System information library.',
    'math': 'Mathematics library.',
    'string': 'String library.',
    'table': 'Table library.',
    'random': 'Random generation.',
    'json': 'JSON encoding/decoding library.',
    'xml': 'XML encoding/decoding library.',
    'csv': 'CSV encoding/decoding library.',
    'base': 'Base encoding/decoding library.',
    'regex': 'Regular expressions library.',
    'crypto': 'Cryptography library.',
    'zip': 'ZIP archive compression/decompression library.',
    'datetime': 'Date and time library.',
    'network': 'Network library: HTTP requests, DNS lookup, ping, file transfer and URL encoding.',
    'ui': 'UI library.'
};

// extension activation entry point
export function activate(context: vscode.ExtensionContext): void {
    // run current file using an integrated terminal
    const runFile = vscode.commands.registerCommand('sinter.runFile', async (): Promise<void> => {
        const editor = vscode.window.activeTextEditor;                // get active editor
        if (!editor || editor.document.languageId !== 'sinter') {       // check if sinter file is open
            vscode.window.showErrorMessage('No Sinter file is open');   // show error message
            return;
        }

        const filePath = editor.document.uri.fsPath;          // get absolute file path
        await editor.document.save();                         // save document before running

        let terminal = vscode.window.terminals.find((t: vscode.Terminal) => t.name === 'Sinter');   // find existing sinter terminal
        if (!terminal) {                                      // terminal doesn't exist yet
            terminal = vscode.window.createTerminal('Sinter');  // create new terminal named Sinter
        }
        
        terminal.show();                                      // bring terminal to front
        terminal.sendText(`sinter "${filePath}"`);              // execute sinter interpreter on current file
    });

    // hover provider for documentation and type hints
    const hover = vscode.languages.registerHoverProvider('sinter', {
        provideHover(document: vscode.TextDocument, position: vscode.Position): vscode.Hover | null {   // called when user hovers over text
            const range = document.getWordRangeAtPosition(position);  // get simple word range at cursor
            const fullRange = document.getWordRangeAtPosition(position, /[a-zA-Z0-9_.]+/);  // get extended range with dots
            if (!fullRange) return null;                          // no word under cursor
            const word = document.getText(fullRange);                 // full word including dots (e.g., "os.output")
            const simpleWord = range ? document.getText(range) : '';  // simple word without dots

            // documentation dictionary for keywords and language constructs
            const docs: Record<string, string> = {
                'function': 'Declares a function.\n\n```sinter\nfunction name(params)\n    // code\n    return value\n```',
                'if': 'Conditional statement.\n\n```sinter\nif condition\n    // code\nelse if other_condition\n    // code\nelse\n    // code\n```',
                'else': 'Default branch in conditional statements.',
                'for': 'Numeric, table, and conditional loops.\n\n```sinter\n// Numeric loop\nfor i = 1, 10\nfor i = 10, 1, -1\n\n// Table loop\nfor value in my_table\n\n// Conditional loop\nfor x < 10\n```',
                'match': 'Constant pattern matching statement.\n\n```sinter\nmatch variable\n    case 404\n        // code\n    case "error"\n        // code\n    case true\n        // code\n    case none\n        // code\n    case\n        // default branch\n```',
                'case': 'Pattern branch inside match statement.\n\n```sinter\nmatch value\n    case 1\n        // matched 1\n    case "text"\n        // matched "text"\n    case\n        // default\n```',
                'return': 'Returns a value from a function.',
                'break': 'Exits the current loop immediately.',
                'continue': 'Skips the rest of the current loop iteration.',
                'import': 'Imports a file or library.\n\n```sinter\nimport os\nimport utils/math.sinter\n```',
                'as': 'Creates an alias for an imported file module.\n\n```sinter\nimport utils/math.sinter as math_utils\nmath_utils.power(2, 3)\n```\n\nCannot be used with built-in modules.',
                'constant': 'Declares a constant variable that cannot be reassigned.\n\n```sinter\nconstant name = "Sinter"\n```',
                'in': 'Keyword for table iteration in for loops.\n\n```sinter\nfor value in table\n    os.output(value)\n```',
                'async': 'Marks a function as asynchronous. Calling it does not run the body — the call returns a future.\n\n```sinter\nasync function add(a, b)\n    return a + b\n```',
                'await': 'Runs an async function body (if not started yet) and gives the result. Works inside `async function` or at top level.\n\n```sinter\nresult = await add(2, 3)  // 5\nvalue = await 42          // 42\n```',
                'and': 'Logical AND operator.',
                'or': 'Logical OR operator.',
                'none': 'Represents the absence of a value.',
                'true': 'Boolean literal — true.',
                'false': 'Boolean literal — false.',
                'number': 'Converts a value to a number.\n\n```sinter\nnumber("42")  // 42\n```',
                'string': 'Converts a value to a string.\n\n```sinter\nstring(42)  // "42"\n```',
                'type': 'Returns the type name of a value as a string.\n\n```sinter\ntype(10)  // "number"\n```',

                ...libDocs                                  // merge library documentation
            };

            if (docs[word]) {                               // check if full word has documentation
                return new vscode.Hover(docs[word]);        // return hover for full word
            }
            
            if (docs[simpleWord]) {                         // check if simple word has documentation
                return new vscode.Hover(docs[simpleWord]);  // return hover for simple word
            }

            return null;                                    // no documentation available
        }
    });

    const completion = vscode.languages.registerCompletionItemProvider('sinter', {
        provideCompletionItems(): vscode.CompletionItem[] {   // called when user triggers autocomplete
            const keywords: string[] = [             // sinter language keywords
                'function', 'if', 'else', 'for', 'in', 'break',
                'continue', 'return', 'import', 'constant', 'and', 'or',
                'match', 'case', 'as', 'async', 'await',
                'true', 'false', 'none'
            ];

            const libs: Array<{ label: string; detail: string }> = Object.entries(libDocs).map(([label, detail]) => ({ label, detail }));  // convert lib docs to completion items

            const items: vscode.CompletionItem[] = [];   // array to hold completion items

            keywords.forEach((kw: string) => {       // add each keyword as completion item
                items.push(new vscode.CompletionItem(kw, vscode.CompletionItemKind.Keyword));
            });

            libs.forEach((lib: { label: string; detail: string }) => {   // add each library as module completion item
                const item = new vscode.CompletionItem(lib.label, vscode.CompletionItemKind.Module);
                item.detail = lib.detail;  // attach library description
                items.push(item);
            });

            // list of standard library functions
            const libFuncs: string[] = [
                'os.output',               'os.input',
                'os.wait',                  'os.exit',
                'os.change_folder',       'os.access',
                'os.current_folder', 'os.list_folder',
                'os.terminate',          'os.execute',
                'os.create_folder',       'os.delete',
                'os.create_file',           'os.size',
                'os.parent_folder',         'os.copy',
                'os.read',                 'os.write',
                'os.append',              'os.exists',
                'os.is_file',          'os.is_folder',
                'os.rename',                'os.move',
                'os.print',         'os.input_hidden', 'os.args',

                'sys.platform',  'sys.architecture',
                'sys.host',              'sys.user',
                'sys.home',      'sys.sinter_version',
                'sys.executable', 'sys.environment',
                'sys.disk',              'sys.temp',
                'sys.is_terminal', 'sys.process_id',

                'math.abs',     'math.round_down',
                'math.round_up',     'math.round',
                'math.sqrt',      'math.exponent',
                'math.log',            'math.sin',
                'math.cos',            'math.tan',
                'math.asin',          'math.acos',
                'math.atan',            'math.pi',
                'math.e',              'math.inf', 'math.max_number',
                'math.is_nan',      'math.is_inf',
                'math.drop_decimal', 'math.power',
                'math.atan2',      'math.radians',
                'math.degrees', 'math.hypotenuse',
                'math.gcd',      'math.factorial',

                'string.length',   'string.lower',
                'string.upper',    'string.slice',
                'string.split',     'string.join',
                'string.trim',      'string.find',
                'string.replace', 'string.repeat',

                'table.remove',   'table.has',
                'table.size',    'table.keys',
                'table.values', 'table.clear',
                'table.copy',   'table.merge',

                'random.float',           'random.integer',
                'random.choice',          'random.shuffle',
                'random.sample',           'random.normal',
                'random.seed',         'random.triangular',
                'random.expovariate', 'random.betavariate',

                'json.decode', 'json.encode',
                
                'xml.decode', 'xml.encode',
                
                'csv.decode', 'csv.encode',
                
                'base.encode_64',       'base.decode_64',
                'base.encode_64url', 'base.decode_64url',
                'base.encode_16',       'base.decode_16',
                'base.encode_32',       'base.decode_32',
                'base.encode_32hex', 'base.decode_32hex',
                'base.encode_62',       'base.decode_62',
                'base.encode_85',       'base.decode_85',

                'regex.find_all', 'regex.replace',
                'regex.split',     'regex.search',

                'crypto.md5',                       'crypto.sha1',
                'crypto.sha256',                  'crypto.sha384',
                'crypto.sha512',
                'crypto.hmac_md5',             'crypto.hmac_sha1',
                'crypto.hmac_sha256',        'crypto.hmac_sha384',
                'crypto.hmac_sha512',
                'crypto.pbkdf2_md5',         'crypto.pbkdf2_sha1',
                'crypto.pbkdf2_sha256',    'crypto.pbkdf2_sha384',
                'crypto.pbkdf2_sha512',
                'crypto.aes128_encrypt',  'crypto.aes128_decrypt',
                'crypto.aes192_encrypt',  'crypto.aes192_decrypt',
                'crypto.aes256_encrypt',  'crypto.aes256_decrypt',
                'crypto.random_hex',     'crypto.compare_strings',
                'crypto.random_integer',    'crypto.random_float',

                'zip.pack', 'zip.unpack',

                'datetime.now',                   'datetime.local',
                'datetime.timestamp',    'datetime.from_timestamp',
                'datetime.to_timestamp',          'datetime.parse',
                'datetime.format',                  'datetime.add',
                'datetime.diff',

                'network.http_get',       'network.http_post',
                'network.http',           'network.download',
                'network.upload',         'network.resolve',
                'network.ping',           'network.local_ip',
                'network.url_encode',     'network.url_decode',

                'ui.init',          'ui.shutdown',
                'ui.set_title',     'ui.window_size',
                'ui.fullscreen',    'ui.tree',
                'ui.render',        'ui.next_event',
                'ui.run',           'ui.tabs',
                'ui.open_file',     'ui.open_folder',
                'ui.save_as',       'ui.key',
                'ui.dialog',        'ui.notification',
                'ui.menubar',       'ui.context_menu',
                'ui.statusbar',     'ui.vbox',
                'ui.hbox',          'ui.panel',
                'ui.vscroll',       'ui.hscroll',
                'ui.spacer',        'ui.text',
                'ui.heading',       'ui.dropdown',
                'ui.separator',     'ui.table',
                'ui.button',        'ui.checkbox',
                'ui.input',         'ui.number_input',
                'ui.text_area', 'ui.icon', 'ui.icon_names',

                'number', 'string', 'type'
            ];

            libFuncs.forEach((func: string) => {  // add each library function as completion item
                const item = new vscode.CompletionItem(func, vscode.CompletionItemKind.Function);
                items.push(item);
            });

            return items;  // return all completion items
        }
    });

    // document symbols for outline view
    const symbols = vscode.languages.registerDocumentSymbolProvider('sinter', {
        provideDocumentSymbols(document: vscode.TextDocument): vscode.DocumentSymbol[] {   // called to build outline view
            const result: vscode.DocumentSymbol[] = [];        // array to hold symbol items
            const text = document.getText();                   // get entire document text

            const funcRegex = /function\s+([a-zA-Z_][a-zA-Z0-9_]*)/g;  // regex to find function definitions
            let match: RegExpExecArray | null;                 // match result variable
            while ((match = funcRegex.exec(text)) !== null) {  // iterate over all function matches
                const pos = document.positionAt(match.index);  // get position of match
                result.push(new vscode.DocumentSymbol(         // create symbol for outline
                    match[1],                                  // function name
                    'function',                                // symbol kind description
                    vscode.SymbolKind.Function,                // symbol type
                    new vscode.Range(pos, pos.translate(0, match[0].length)),  // selection range
                    new vscode.Range(pos, pos.translate(0, match[0].length))   // full range
                ));
            }

            return result;  // return symbols for outline view
        }
    });

    context.subscriptions.push(runFile, hover, completion, symbols);  // register all providers
}

export function deactivate(): void {}                    // extension deactivation (no cleanup needed)