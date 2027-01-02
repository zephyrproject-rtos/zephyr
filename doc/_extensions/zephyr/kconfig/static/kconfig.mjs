/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

const DB_FILE = 'kconfig.json';
const RESULTS_PER_PAGE_OPTIONS = [10, 25, 50];
const NARROW_KINDS = { path: 'Path', menu: 'Menu', module: 'Module' };
const SYSBUILD = 'sysbuild';
const NARROW_MAX_SCOPES = 10;
let zephyr_gh_base_url;
let zephyr_version;

/* search state */
let db;
let scopes = [];
let urlQuery = '';
let narrowKind = 'path';
let narrowExpanded = false;
let searchOffset;
let maxResults = RESULTS_PER_PAGE_OPTIONS[0];

/* elements */
let input;
let scopeList;
let narrow;
let narrowTitle;
let narrowKinds;
let narrowList;
let searchTools;
let summaryText;
let summaryTrees;
let results;
let navigation;
let navigationPagesText;
let navigationPrev;
let navigationNext;

/**
 * Show an error message.
 * @param {String} message Error message.
 */
function showError(message) {
    const admonition = document.createElement('div');
    admonition.className = 'admonition error';
    results.replaceChildren(admonition);

    const admonitionTitle = document.createElement('p');
    admonitionTitle.className = 'admonition-title';
    admonition.appendChild(admonitionTitle);

    const admonitionTitleText = document.createTextNode('Error');
    admonitionTitle.appendChild(admonitionTitleText);

    const admonitionContent = document.createElement('p');
    admonition.appendChild(admonitionContent);

    const admonitionContentText = document.createTextNode(message);
    admonitionContent.appendChild(admonitionContentText);
}

/**
 * Show a progress message.
 * @param {String} message Progress message.
 */
function showProgress(message) {
    const p = document.createElement('p');
    p.className = 'centered';
    results.replaceChildren(p);

    const pText = document.createTextNode(message);
    p.appendChild(pText);
}

/**
 * Generate a GitHub link for a given file path in the Zephyr repository.
 * @param {string} path - The file path in the repository.
 * @param {number} [line] - Optional line number to link to.
 * @param {string} [mode=blob] - The mode (blob or edit). Defaults to 'blob'.
 * @param {string} [revision=main] - The branch, tag, or commit hash. Defaults to 'main'.
 * @returns {string} - The generated GitHub URL.
 */
function getGithubLink(path, line, mode = "blob", revision = "main") {
    if (!zephyr_gh_base_url) {
        return;
    }

    let url = [
        zephyr_gh_base_url,
        mode,
        revision,
        path
    ].join("/");

    if (line !== undefined){
        url +=  `#L${line}`;
    }

    return url;
}


/**
 * Render a Kconfig literal property.
 * @param {Element} parent Parent element.
 * @param {String} title Title.
 * @param {Element} contentElement Content Element.
 */
function renderKconfigPropLiteralElement(parent, title, contentElement)
{
    const term = document.createElement('dt');
    parent.appendChild(term);

    const termText = document.createTextNode(title);
    term.appendChild(termText);

    const details = document.createElement('dd');
    parent.appendChild(details);

    const code = document.createElement('code');
    code.className = 'docutils literal';
    details.appendChild(code);

    const literal = document.createElement('span');
    literal.className = 'pre';
    code.appendChild(literal);

    literal.appendChild(contentElement);
}

/**
 * Render a Kconfig literal property.
 * @param {Element} parent Parent element.
 * @param {String} title Title.
 * @param {String} content Content.
 */
function renderKconfigPropLiteral(parent, title, content) {
    const contentElement = document.createTextNode(content);
    renderKconfigPropLiteralElement(parent, title, contentElement);
}

/**
 * Render a Kconfig list property.
 * @param {Element} parent Parent element.
 * @param {String} title Title.
 * @param {list} elements List of elements.
 * @param {boolean} linkElements Whether to link elements (treat each element
 *                  as an unformatted option)
 */
function renderKconfigPropList(parent, title, elements, linkElements) {
    if (elements.length === 0) {
        return;
    }

    const term = document.createElement('dt');
    parent.appendChild(term);

    const termText = document.createTextNode(title);
    term.appendChild(termText);

    const details = document.createElement('dd');
    parent.appendChild(details);

    const list = document.createElement('ul');
    list.className = 'simple';
    details.appendChild(list);

    elements.forEach(element => {
        const listItem = document.createElement('li');
        list.appendChild(listItem);

        if (linkElements) {
            const link = document.createElement('a');
            link.href = '#' + element;
            listItem.appendChild(link);

            const linkText = document.createTextNode(element);
            link.appendChild(linkText);
        } else {
            /* using HTML since element content is pre-formatted */
            listItem.innerHTML = element;
        }
    });
}

/**
 * Render a Kconfig list property.
 * @param {Element} parent Parent element.
 * @param {list} elements List of elements.
 * @returns
 */
function renderKconfigDefaults(parent, defaults, alt_defaults) {
    if (defaults.length === 0 && alt_defaults.length === 0) {
        return;
    }

    const term = document.createElement('dt');
    parent.appendChild(term);

    const termText = document.createTextNode('Defaults');
    term.appendChild(termText);

    const details = document.createElement('dd');
    parent.appendChild(details);

    if (defaults.length > 0) {
        const list = document.createElement('ul');
        list.className = 'simple';
        details.appendChild(list);

        defaults.forEach(entry => {
            const listItem = document.createElement('li');
            list.appendChild(listItem);

            /* using HTML since default content may be pre-formatted */
            listItem.innerHTML = entry;
        });
    }

    if (alt_defaults.length > 0) {
        const list = document.createElement('ul');
        list.className = 'simple';
        list.style.display = 'none';
        details.appendChild(list);

        alt_defaults.forEach(entry => {
            const listItem = document.createElement('li');
            list.appendChild(listItem);

            /* using HTML since default content may be pre-formatted */
            listItem.innerHTML = `
                ${entry[0]}
                <em>at</em>
                <code class="docutils literal">
                    <span class"pre">${entry[1]}</span>
                </code>`;
        });

        const show = document.createElement('a');
        show.onclick = () => {
            if (list.style.display === 'none') {
                list.style.display = 'block';
            } else {
                list.style.display = 'none';
            }
        };
        details.appendChild(show);

        const showText = document.createTextNode('Show/Hide other defaults');
        show.appendChild(showText);
    }
}

/**
 * Create a link that searches the options in a scope.
 * @param {String} text Text of the link.
 * @param {String} kind Kind of scope (path, menu, module or kind).
 * @param {String} value Value of the scope.
 * @param {Object} [base] Query to narrow, the scope replaces its scopes of the same kind.
 * @returns {Element} Link.
 */
function createScopeLink(text, kind, value, base = { scopes: [], terms: [] }) {
    const query = {
        scopes: base.scopes.filter(scope => scope.kind !== kind || scope.exclude),
        terms: base.terms
    };
    query.scopes.push({ kind: kind, value: value, exclude: false });

    const link = document.createElement('a');
    link.href = '#!' + encodeURI(serializeQuery(query));
    if (kind === 'kind') {
        link.title = `Show only the ${value} options`;
    } else {
        link.title = `Show the options of this ${kind}`;
    }
    link.textContent = text;

    return link;
}

/**
 * Render a Kconfig entry.
 * @param {Object} entry Kconfig entry.
 */
function renderKconfigEntry(entry) {
    const container = document.createElement('dl');
    container.className = 'kconfig';

    /* title (name and permalink) */
    const title = document.createElement('dt');
    title.className = 'sig sig-object';
    container.appendChild(title);

    const name = document.createElement('span');
    name.className = 'pre';
    title.appendChild(name);

    const nameText = document.createTextNode(entry.name);
    name.appendChild(nameText);

    if (entry.tree === SYSBUILD) {
        const sysbuild = createScopeLink(SYSBUILD, 'kind', SYSBUILD);
        sysbuild.className = 'kconfig-sysbuild';
        title.appendChild(sysbuild);
    }

    const permalink = document.createElement('a');
    permalink.className = 'headerlink';
    permalink.href = '#' + entry.name;
    title.appendChild(permalink);

    const permalinkText = document.createTextNode('\uf0c1');
    permalink.appendChild(permalinkText);

    /* details */
    const details = document.createElement('dd');
    container.append(details);

    /* prompt and help */
    const prompt = document.createElement('p');
    details.appendChild(prompt);

    const promptTitle = document.createElement('em');
    prompt.appendChild(promptTitle);

    const promptTitleText = document.createTextNode('');
    promptTitle.appendChild(promptTitleText);
    if (entry.prompt) {
        promptTitleText.nodeValue = entry.prompt;
    } else {
        promptTitleText.nodeValue = 'No prompt - not directly user assignable.';
    }

    if (entry.help) {
        const help = document.createElement('p');
        details.appendChild(help);

        const helpText = document.createTextNode(entry.help);
        help.appendChild(helpText);
    }

    /* symbol properties (defaults, selects, etc.) */
    const props = document.createElement('dl');
    props.className = 'field-list simple';
    details.appendChild(props);

    renderKconfigPropLiteral(props, 'Type', entry.type);
    if (entry.dependencies) {
        renderKconfigPropList(props, 'Dependencies', [entry.dependencies]);
    }
    renderKconfigDefaults(props, entry.defaults, entry.alt_defaults);
    renderKconfigPropList(props, 'Selects', entry.selects, false);
    renderKconfigPropList(props, 'Selected by', entry.selected_by, true);
    renderKconfigPropList(props, 'Implies', entry.implies, false);
    renderKconfigPropList(props, 'Implied by', entry.implied_by, true);
    renderKconfigPropList(props, 'Ranges', entry.ranges, false);
    renderKconfigPropList(props, 'Choices', entry.choices, false);

    /* symbol location, with the scope of each directory and a permalink to the file */
    const locationElement = document.createDocumentFragment();
    const directories = entry.filename.split('/');
    const file = `${directories.pop()}:${entry.linenr}`;

    directories.forEach((directory, index) => {
        const path = directories.slice(0, index + 1).join('/') + '/';
        locationElement.append(createScopeLink(directory, 'path', path), '/');
    });

    let locationPermalink;
    if (!entry.filename.startsWith('<module:')) {
        locationPermalink = getGithubLink(entry.filename, entry.linenr, "blob", zephyr_version);
    }

    if (locationPermalink) {
        const locationPermalinkElement = document.createElement('a');
        locationPermalinkElement.className = 'reference external';
        locationPermalinkElement.href = locationPermalink;
        locationPermalinkElement.textContent = file;
        locationElement.append(locationPermalinkElement);
    } else {
        locationElement.append(file);
    }

    renderKconfigPropLiteralElement(props, 'Location', locationElement);

    /* menu path, with the scope of each menu */
    const tree = { scopes: [], terms: [] };
    if (entry.tree === SYSBUILD) {
        tree.scopes.push({ kind: 'kind', value: SYSBUILD, exclude: false });
    }

    const menuPathElement = document.createDocumentFragment();
    const menus = entry.menupath.split(' > ');

    menuPathElement.append(menus.shift());
    menus.forEach((menu, index) => {
        const menuPath = menus.slice(0, index + 1).join(' > ');
        menuPathElement.append(' > ', createScopeLink(menu, 'menu', menuPath, tree));
    });

    renderKconfigPropLiteralElement(props, 'Menu path', menuPathElement);

    if (entry.module) {
        const moduleElement = createScopeLink(entry.module, 'module', entry.module, tree);
        renderKconfigPropLiteralElement(props, 'Module', moduleElement);
    }

    return container;
}

/**
 * Split a query into scopes and search terms.
 *
 * A scope restricts the search to the options below a ``path:<prefix>``, in a
 * ``menu:<menu path>``, of a ``module:<name>`` or of a ``kind:<application|sysbuild>``, or
 * excludes them when prefixed with ``-``. A value that contains spaces is enclosed in double
 * quotes.
 *
 * @param {String} value Query.
 * @returns {Object} Scopes and search terms of the query.
 */
function parseQuery(value) {
    const query = { scopes: [], terms: [] };
    const tokens = /(-?)(path|menu|module|kind):(?:"((?:[^"\\]|\\.)*)"|([^\s"]\S*))|\S+/g;

    for (const [token, exclude, kind, quoted, bare] of value.matchAll(tokens)) {
        const scopeValue = quoted !== undefined ? quoted.replace(/\\(.)/g, '$1') : bare;

        if (scopeValue) {
            query.scopes.push({ kind: kind, value: scopeValue, exclude: exclude === '-' });
        } else {
            query.terms.push(token);
        }
    }

    return query;
}

/**
 * Format a query as a string that parseQuery() can read back.
 * @param {Object} query Scopes and search terms.
 * @returns {String} Query.
 */
function serializeQuery(query) {
    return query.scopes.map(scope => {
        let value = scope.value;
        if (/[\s"]/.test(value)) {
            value = '"' + value.replace(/(["\\])/g, '\\$1') + '"';
        }

        return (scope.exclude ? '-' : '') + scope.kind + ':' + value;
    }).concat(query.terms).join(' ');
}

/**
 * Get the query to search: the selected scopes and the content of the input.
 * @returns {Object} Scopes, search terms and string value of the query.
 */
function getQuery() {
    const typed = parseQuery(input.value);
    const query = { scopes: scopes.concat(typed.scopes), terms: typed.terms };
    query.value = serializeQuery(query);

    return query;
}

/**
 * Set the query to search.
 * @param {String} value Query.
 */
function setQuery(value) {
    const query = parseQuery(value);

    scopes = query.scopes;
    input.value = query.terms.join(' ');
    renderScopes();
}

/** Move the scopes typed in the input to the selected scopes. */
function selectTypedScopes() {
    const typed = parseQuery(input.value);
    if (typed.scopes.length === 0) {
        return;
    }

    const separator = typed.terms.length > 0 && /\s$/.test(input.value) ? ' ' : '';

    scopes.push(...typed.scopes);
    input.value = typed.terms.join(' ') + separator;
    renderScopes();
}

/**
 * Remove a selected scope and search again.
 * @param {number} index Index of the scope.
 */
function removeScope(index) {
    scopes.splice(index, 1);
    renderScopes();

    searchOffset = 0;
    doSearch();
}

/** Render the selected scopes. */
function renderScopes() {
    scopeList.replaceChildren();

    scopes.forEach((scope, index) => {
        const item = document.createElement('span');
        item.className = 'scope';
        scopeList.appendChild(item);

        const kind = document.createElement('span');
        kind.className = 'scope-kind';
        kind.textContent = (scope.exclude ? 'not ' : '') + scope.kind;
        item.appendChild(kind);

        const value = document.createElement('span');
        value.className = 'scope-value';
        value.textContent = scope.value;
        item.appendChild(value);

        const remove = document.createElement('button');
        remove.title = 'Remove';
        remove.textContent = '\u00d7';
        remove.onclick = () => removeScope(index);
        item.appendChild(remove);
    });
}

/**
 * Get the Kconfig tree that the menu and module scopes of a query refer to.
 * @param {Object} query Scopes and search terms.
 * @returns {String} The sysbuild tree if the query selects it, else the application one.
 */
function getTree(query) {
    const sysbuild = query.scopes.some(
        scope => scope.kind === 'kind' && scope.value === SYSBUILD && !scope.exclude
    );

    return sysbuild ? SYSBUILD : 'application';
}

/**
 * Check if a Kconfig entry is in a scope.
 * @param {Object} entry Kconfig entry.
 * @param {Object} scope Scope.
 * @param {String} tree Kconfig tree that menu and module scopes refer to.
 * @returns {boolean} Whether the entry is in the scope.
 */
function inScope(entry, scope, tree) {
    if (scope.kind === 'path') {
        return entry.filename.startsWith(scope.value);
    }

    if (scope.kind === 'kind') {
        return entry.tree === scope.value;
    }

    /* each tree has its own menus and modules */
    if (entry.tree !== tree) {
        return false;
    }

    if (scope.kind === 'menu') {
        const menu = '(Top) > ' + scope.value;
        return entry.menupath === menu || entry.menupath.startsWith(menu + ' > ');
    }

    return entry.module === scope.value;
}

/**
 * Count the entries in each scope one level below a parent scope.
 * @param {Array} entries Kconfig entries.
 * @param {String} kind Kind of scope.
 * @param {String} parent Value of the parent scope, empty for the top level.
 * @returns {Array} Value and number of entries of each scope, largest first.
 */
function countScopes(entries, kind, parent) {
    const counts = new Map();

    entries.forEach(entry => {
        let value;

        if (kind === 'path') {
            const end = entry.filename.indexOf('/', parent.length);
            value = end < 0 ? entry.filename : entry.filename.substring(0, end + 1);
        } else if (kind === 'menu') {
            const menu = entry.menupath.substring('(Top) > '.length);
            const end = menu.indexOf(' > ', parent ? parent.length + 3 : 0);
            value = end < 0 ? menu : menu.substring(0, end);
        } else {
            value = entry.module;
        }

        if (value && value !== parent) {
            counts.set(value, (counts.get(value) || 0) + 1);
        }
    });

    return [...counts].sort((a, b) => b[1] - a[1]);
}

/**
 * Render the scopes that the search results can be narrowed to.
 * @param {Array} entries Kconfig entries found by the search.
 * @param {Object} query Query that was searched.
 */
function renderNarrow(entries, query) {
    const kind = narrowKind;
    const parent = query.scopes.filter(scope => scope.kind === kind && !scope.exclude)
                               .map(scope => scope.value).pop() || '';
    const tree = getTree(query);
    const counts = countScopes(
        kind === 'menu' || kind === 'module' ? entries.filter(entry => entry.tree === tree)
                                             : entries,
        kind, parent
    );

    let prefix = 0;
    if (kind === 'path') {
        prefix = parent.lastIndexOf('/') + 1;
    } else if (kind === 'menu' && parent) {
        prefix = parent.length + 3;
    }

    narrow.style.display = entries.length > 0 ? '' : 'none';
    narrowTitle.textContent = query.value ? 'Narrow by' : 'Browse by';
    narrowList.replaceChildren();

    for (const button of narrowKinds.children) {
        button.setAttribute('aria-pressed', button.value === kind);
    }

    const shown = narrowExpanded ? counts.length : NARROW_MAX_SCOPES;

    counts.slice(0, shown).forEach(([value, count]) => {
        const link = createScopeLink(value.substring(prefix), kind, value, query);
        narrowList.appendChild(link);

        const number = document.createElement('span');
        number.textContent = count;
        link.appendChild(number);
    });

    if (counts.length > shown) {
        const more = document.createElement('button');
        more.textContent = `${counts.length - shown} more`;
        more.onclick = () => {
            narrowExpanded = true;
            renderNarrow(entries, query);
        };
        narrowList.appendChild(more);
    }
}

/**
 * Render the links that tell the application options and the sysbuild ones apart.
 * @param {Array} entries Kconfig entries found by the search, in either tree.
 * @param {Object} query Query that was searched.
 */
function renderTrees(entries, query) {
    const sysbuild = entries.filter(entry => entry.tree === SYSBUILD).length;

    summaryTrees.replaceChildren();
    if (sysbuild === 0 || sysbuild === entries.length) {
        return;
    }

    const base = {
        scopes: query.scopes.filter(scope => scope.kind !== 'kind'),
        terms: query.terms
    };
    const selected = query.scopes.filter(scope => scope.kind === 'kind' && !scope.exclude)
                                 .map(scope => scope.value).pop();

    const all = document.createElement('a');
    all.href = '#!' + encodeURI(serializeQuery(base));
    all.textContent = 'All';

    [
        [all, entries.length, !selected],
        [createScopeLink('Application', 'kind', 'application', base),
         entries.length - sysbuild, selected === 'application'],
        [createScopeLink('Sysbuild', 'kind', SYSBUILD, base), sysbuild, selected === SYSBUILD]
    ].forEach(([link, count, current]) => {
        const number = document.createElement('span');
        number.textContent = count;
        link.appendChild(number);
        link.setAttribute('aria-current', current);
        summaryTrees.appendChild(link);
    });
}

/** Perform a search and display the results. */
function doSearch() {
    const query = getQuery();

    /* replace current state (to handle back button), with the query in the URL */
    let url = window.location;
    if (query.value !== urlQuery) {
        url = window.location.pathname + window.location.search;
        if (query.value) {
            url += '#!' + encodeURI(query.value);
        }
        urlQuery = query.value;
        narrowExpanded = false;
    }

    history.replaceState({
        value: query.value,
        searchOffset: searchOffset
    }, '', url);

    /* nothing to search for */
    if (!query.value) {
        results.replaceChildren();
        navigation.style.visibility = 'hidden';
        searchTools.style.visibility = 'hidden';
        renderNarrow(db, query);
        return;
    }

    /* perform search */
    const regexes = query.terms.map(
        element => new RegExp(element.toLowerCase())
    );
    const kinds = query.scopes.filter(scope => scope.kind === 'kind');
    const included = query.scopes.filter(scope => !scope.exclude && scope.kind !== 'kind');
    const excluded = query.scopes.filter(scope => scope.exclude && scope.kind !== 'kind');
    const tree = getTree(query);

    const found = db.filter(entry =>
        included.every(scope => inScope(entry, scope, tree)) &&
        !excluded.some(scope => inScope(entry, scope, tree))
    ).map(entry => {
        let nameMatches = 0;
        let promptMatches = 0;
        const name = entry.name.toLowerCase();
        const prompt = entry.prompt ? entry.prompt.toLowerCase() : "";

        regexes.forEach(regex => {
            if (name.search(regex) >= 0) nameMatches++;
            if (prompt.search(regex) >= 0) promptMatches++;
        });

        const totalMatches = Math.max(nameMatches, promptMatches);
        if (totalMatches < regexes.length) {
            return null;
        }

        const NAME_WEIGHT = 2.0;
        const PROMPT_WEIGHT = 1.0;
        /* Apply field-length normalization (the shorter the field, the higher its relevance) */
        const nameFieldNorm = 1.0 / Math.sqrt(name.length);
        const promptFieldNorm = prompt ? 1.0 / Math.sqrt(prompt.length) : 0;

        const score = (nameMatches * NAME_WEIGHT * nameFieldNorm) +
                      (promptMatches * PROMPT_WEIGHT * promptFieldNorm);

        return { entry, score };
    }).filter(result => result !== null);

    /* the kind scope comes last, to count the options of the other kind */
    const scoredResults = found.filter(
        result => kinds.every(scope => inScope(result.entry, scope, tree) !== scope.exclude)
    ).sort((a, b) => b.score - a.score);

    /* without search terms, follow the order of the Kconfig files */
    if (regexes.length === 0) {
        scoredResults.sort((a, b) =>
            (a.entry.filename > b.entry.filename) - (a.entry.filename < b.entry.filename) ||
            a.entry.linenr - b.entry.linenr
        );
    }

    renderNarrow(scoredResults.map(result => result.entry), query);

    const count = scoredResults.length;
    const searchResults = scoredResults.slice(searchOffset, searchOffset + maxResults)
                                       .map(result => result.entry);

    /* show results count and search tools */
    summaryText.nodeValue = `${count} options match your search.`;
    renderTrees(found.map(result => result.entry), query);
    searchTools.style.visibility = 'visible';

    /* update navigation */
    navigation.style.visibility = 'visible';
    navigationPrev.disabled = searchOffset - maxResults < 0;
    navigationNext.disabled = searchOffset + maxResults > count;

    const currentPage = Math.floor(searchOffset / maxResults) + 1;
    const totalPages = Math.floor(count / maxResults) + 1;
    navigationPagesText.nodeValue = `Page ${currentPage} of ${totalPages}`;

    /* render Kconfig entries */
    results.replaceChildren();
    searchResults.forEach(entry => {
        results.appendChild(renderKconfigEntry(entry));
    });
}

/** Do a search from URL hash */
function doSearchFromURL() {
    const rawOption = window.location.hash.substring(1);
    if (!rawOption) {
        return;
    }

    const option = decodeURIComponent(rawOption);
    const value = serializeQuery(
        parseQuery(option.startsWith('!') ? option.substring(1) : '^' + option + '$')
    );

    /* nothing to do if the query was already restored from the history */
    if (value === getQuery().value) {
        return;
    }

    urlQuery = value;
    narrowExpanded = false;
    setQuery(value);

    searchOffset = 0;
    doSearch();
}

function setupKconfigSearch() {
    /* populate kconfig-search container */
    const container = document.getElementById('__kconfig-search');
    if (!container) {
        console.error("Couldn't find Kconfig search container");
        return;
    }

    /* create input field */
    const inputContainer = document.createElement('div');
    inputContainer.className = 'input-container'
    container.appendChild(inputContainer)

    input = document.createElement('input');
    input.placeholder = 'Type a Kconfig option name (RegEx allowed)';
    input.type = 'text';
    inputContainer.appendChild(input);

    const copyLinkButton = document.createElement('button');
    copyLinkButton.title = "Copy link to results";
    copyLinkButton.onclick = () => {
        if (!window.isSecureContext) {
            console.error("Cannot copy outside of a secure context");
            return;
        }

        const copyURL = window.location.protocol + '//' + window.location.host +
        window.location.pathname + '#!' + getQuery().value;

        navigator.clipboard.writeText(encodeURI(copyURL));
    }
    inputContainer.appendChild(copyLinkButton)

    const copyLinkText = document.createTextNode('🔗');
    copyLinkButton.appendChild(copyLinkText);

    /* create selected scopes container, in front of the input */
    scopeList = document.createElement('span');
    scopeList.className = 'search-scopes';
    inputContainer.insertBefore(scopeList, input);

    /* create container of the scopes to narrow the search to */
    narrow = document.createElement('div');
    narrow.className = 'search-narrow';
    narrow.style.display = 'none';
    container.appendChild(narrow);

    narrowTitle = document.createElement('span');
    narrow.appendChild(narrowTitle);

    narrowKinds = document.createElement('span');
    narrowKinds.className = 'narrow-kinds';
    narrow.appendChild(narrowKinds);

    Object.entries(NARROW_KINDS).forEach(([value, text]) => {
        const button = document.createElement('button');
        button.value = value;
        button.textContent = text;
        button.onclick = () => {
            narrowKind = value;
            narrowExpanded = false;
            doSearch();
        };
        narrowKinds.appendChild(button);
    });

    narrowList = document.createElement('span');
    narrowList.className = 'narrow-scopes';
    narrow.appendChild(narrowList);

    /* create search tools container */
    searchTools = document.createElement('div');
    searchTools.className = 'search-tools';
    searchTools.style.visibility = 'hidden';
    container.appendChild(searchTools);

    /* create search summary */
    const searchSummaryContainer = document.createElement('div');
    searchSummaryContainer.className = 'search-summary';
    searchTools.appendChild(searchSummaryContainer);

    const searchSummary = document.createElement('p');
    searchSummaryContainer.appendChild(searchSummary);

    summaryText = document.createTextNode('');
    searchSummary.appendChild(summaryText);

    summaryTrees = document.createElement('span');
    summaryTrees.className = 'search-trees';
    searchSummaryContainer.appendChild(summaryTrees);

    /* create results per page selector */
    const resultsPerPageContainer = document.createElement('div');
    resultsPerPageContainer.className = 'results-per-page-container';
    searchTools.appendChild(resultsPerPageContainer);

    const resultsPerPageTitle = document.createElement('span');
    resultsPerPageTitle.className = 'results-per-page-title';
    resultsPerPageContainer.appendChild(resultsPerPageTitle);

    const resultsPerPageTitleText = document.createTextNode('Results per page:');
    resultsPerPageTitle.appendChild(resultsPerPageTitleText);

    const resultsPerPageSelect = document.createElement('select');
    resultsPerPageSelect.onchange = (event) => {
        maxResults = parseInt(event.target.value);
        searchOffset = 0;
        doSearch();
    }
    resultsPerPageContainer.appendChild(resultsPerPageSelect);

    RESULTS_PER_PAGE_OPTIONS.forEach((value, index) => {
        const option = document.createElement('option');
        option.value = value;
        option.text = value;
        option.selected = index === 0;
        resultsPerPageSelect.appendChild(option);
    });

    /* create search results container */
    results = document.createElement('div');
    container.appendChild(results);

    /* create search navigation */
    navigation = document.createElement('div');
    navigation.className = 'search-nav';
    navigation.style.visibility = 'hidden';
    container.appendChild(navigation);

    navigationPrev = document.createElement('button');
    navigationPrev.className = 'btn';
    navigationPrev.disabled = true;
    navigationPrev.onclick = () => {
        searchOffset -= maxResults;
        doSearch();
        window.scroll(0, 0);
    }
    navigation.appendChild(navigationPrev);

    const navigationPrevText = document.createTextNode('Previous');
    navigationPrev.appendChild(navigationPrevText);

    const navigationPages = document.createElement('p');
    navigation.appendChild(navigationPages);

    navigationPagesText = document.createTextNode('');
    navigationPages.appendChild(navigationPagesText);

    navigationNext = document.createElement('button');
    navigationNext.className = 'btn';
    navigationNext.disabled = true;
    navigationNext.onclick = () => {
        searchOffset += maxResults;
        doSearch();
        window.scroll(0, 0);
    }
    navigation.appendChild(navigationNext);

    const navigationNextText = document.createTextNode('Next');
    navigationNext.appendChild(navigationNextText);

    /* load database */
    showProgress('Loading database...');

    fetch(DB_FILE)
        .then(response => response.json())
        .then(json => {
            db = json["symbols"];
            zephyr_gh_base_url = json["gh_base_url"];
            zephyr_version = json["zephyr_version"];

            results.replaceChildren();

            /* install event listeners */
            input.addEventListener('input', () => {
                if (/\s$/.test(input.value)) {
                    selectTypedScopes();
                }

                searchOffset = 0;
                doSearch();
            });

            input.addEventListener('change', selectTypedScopes);

            input.addEventListener('keydown', (event) => {
                if (event.key !== 'Backspace' || event.repeat || input.value) {
                    return;
                }

                if (scopes.length > 0) {
                    removeScope(scopes.length - 1);
                }
            });

            /* install hash change listener (for links) */
            window.addEventListener('hashchange', doSearchFromURL);

            /* handle back/forward navigation */
            window.addEventListener('popstate', (event) => {
                if (!event.state) {
                    return;
                }

                setQuery(event.state.value);
                searchOffset = event.state.searchOffset;
                doSearch();
            });

            /* perform initial search */
            renderNarrow(db, getQuery());
            if (input.value) {
                searchOffset = 0;
                doSearch();
            } else {
                doSearchFromURL();
            }
        }, error => {
            showError(`Kconfig database could not be loaded (${error})`);
        });
}

setupKconfigSearch();
