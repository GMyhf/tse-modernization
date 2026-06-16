const RESULTS_PER_PAGE = 20;

let currentQuery = '';
let currentPage = 1;
let els = {};

document.addEventListener('DOMContentLoaded', () => {
  els = {
    form: document.getElementById('search-form'),
    input: document.getElementById('q'),
    submit: document.getElementById('search-submit'),
    stats: document.getElementById('stats'),
    state: document.getElementById('state'),
    results: document.getElementById('results'),
    pagination: document.getElementById('pagination'),
    queryPill: document.getElementById('query-pill'),
    resultsPanel: document.querySelector('.results-panel'),
    overlay: document.getElementById('snapshot-overlay'),
    snapshotFrame: document.getElementById('snapshot-frame'),
    snapshotClose: document.getElementById('snapshot-close'),
    snapshotUrl: document.getElementById('snapshot-url'),
    snapshotLoading: document.getElementById('snapshot-loading'),
  };

  els.input.focus();

  els.form.addEventListener('submit', async (event) => {
    event.preventDefault();
    const query = els.input.value.trim();
    if (!query) return;

    currentQuery = query;
    currentPage = 1;
    updateUrl(query);
    await doSearch(query, 1);
  });

  els.pagination.addEventListener('click', (event) => {
    const link = event.target.closest('.page-link');
    if (!link) return;

    event.preventDefault();
    const page = Number.parseInt(link.dataset.page, 10);
    if (!page || page === currentPage) return;

    currentPage = page;
    doSearch(currentQuery, page);
    els.resultsPanel.scrollIntoView({ behavior: 'smooth', block: 'start' });
  });

  els.results.addEventListener('click', (event) => {
    const link = event.target.closest('.snapshot-link');
    if (!link) return;

    event.preventDefault();
    openSnapshot(link.dataset.url);
  });

  els.snapshotClose.addEventListener('click', closeSnapshot);
  els.snapshotFrame.addEventListener('load', () => {
    els.snapshotLoading.classList.add('hidden');
  });

  document.addEventListener('keydown', (event) => {
    if (event.key === 'Escape' && !els.overlay.classList.contains('hidden')) {
      closeSnapshot();
    }
  });

  window.addEventListener('popstate', () => {
    const query = new URLSearchParams(window.location.search).get('q') || '';
    els.input.value = query;
    currentQuery = query;
    currentPage = 1;
    if (query) doSearch(query, 1);
    else resetSearch();
  });

  const initialQuery = new URLSearchParams(window.location.search).get('q');
  if (initialQuery) {
    els.input.value = initialQuery;
    currentQuery = initialQuery;
    doSearch(initialQuery, 1);
  }
});

async function doSearch(query, page) {
  setLoading(query);

  try {
    const response = await fetch(`/api/search?q=${encodeURIComponent(query)}&p=${page}`);
    if (!response.ok) {
      showState('error', 'Search failed', `The server returned HTTP ${response.status}.`);
      return;
    }

    const data = await response.json();
    renderSearchData(data, query, page);
  } catch (error) {
    showState('error', 'Search failed', error.message || 'Unable to reach the local search server.');
  } finally {
    els.submit.disabled = false;
    els.submit.textContent = 'Search';
    els.resultsPanel.setAttribute('aria-busy', 'false');
  }
}

function renderSearchData(data, query, page) {
  const total = Number(data.total || 0);
  const elapsed = Number(data.time_ms || 0);
  const start = total ? (page - 1) * RESULTS_PER_PAGE + 1 : 0;
  const end = Math.min(page * RESULTS_PER_PAGE, total);

  els.stats.textContent = total
    ? `${start}-${end} of ${formatNumber(total)} results in ${elapsed.toFixed(1)} ms`
    : `No results for "${query}"`;

  els.queryPill.textContent = query;
  els.queryPill.classList.remove('hidden');

  if (data.results && data.results.length > 0) {
    els.state.classList.add('hidden');
    els.results.innerHTML = data.results
      .map((result, index) => renderResult(result, start + index))
      .join('');
  } else {
    els.results.innerHTML = '';
    showState('empty', 'No matching pages', 'Try a broader term or build an index with crawled data first.', false);
  }

  const totalPages = Math.ceil(total / RESULTS_PER_PAGE);
  if (totalPages > 1) {
    els.pagination.classList.remove('hidden');
    els.pagination.innerHTML = renderPagination(page, totalPages);
  } else {
    els.pagination.classList.add('hidden');
    els.pagination.innerHTML = '';
  }
}

function renderResult(result, rank) {
  const rawUrl = result.url || '';
  const url = escapeHtml(rawUrl);
  const title = escapeHtml(result.title || rawUrl || '(no title)');
  const snippet = sanitizeSnippet(result.snippet || 'No preview text is available for this page.');
  const size = result.size ? `<span>${formatSize(result.size)}</span>` : '';
  const host = escapeHtml(getHost(rawUrl) || rawUrl);

  return `
    <li class="result-item">
      <div class="result-kicker">
        <span class="result-rank">${rank}</span>
        <span class="result-url" title="${url}">${host}</span>
      </div>
      <div class="result-title">
        <a href="${url}" target="_blank" rel="noopener noreferrer">${title}</a>
      </div>
      <div class="result-snippet">${snippet}</div>
      <div class="result-meta">
        <a href="#" class="snapshot-link" data-url="${escapeHtml(encodeURIComponent(rawUrl))}">Cached snapshot</a>
        ${size}
      </div>
    </li>`;
}

function renderPagination(current, total) {
  const maxShow = 7;
  let start = Math.max(1, current - Math.floor(maxShow / 2));
  const end = Math.min(total, start + maxShow - 1);
  start = Math.max(1, end - maxShow + 1);

  const parts = [];
  if (current > 1) {
    parts.push(`<a href="#" class="page-link" data-page="${current - 1}">Previous</a>`);
  }

  for (let page = start; page <= end; page++) {
    if (page === current) {
      parts.push(`<span class="current" aria-current="page">${page}</span>`);
    } else {
      parts.push(`<a href="#" class="page-link" data-page="${page}">${page}</a>`);
    }
  }

  if (current < total) {
    parts.push(`<a href="#" class="page-link" data-page="${current + 1}">Next</a>`);
  }

  return parts.join('');
}

function setLoading(query) {
  els.submit.disabled = true;
  els.submit.textContent = 'Searching...';
  els.resultsPanel.setAttribute('aria-busy', 'true');
  els.results.innerHTML = '';
  els.pagination.classList.add('hidden');
  els.pagination.innerHTML = '';
  els.queryPill.textContent = query;
  els.queryPill.classList.remove('hidden');
  els.stats.textContent = 'Searching local index...';
  showState('loading', 'Searching index', 'Looking up matching documents and cached metadata.', true);
}

function showState(kind, title, message, keepResultsHidden = true) {
  els.state.className = `state ${kind}`;
  els.state.innerHTML = `
    <span class="state-icon" aria-hidden="true">${stateIcon(kind)}</span>
    <h2>${escapeHtml(title)}</h2>
    <p>${escapeHtml(message)}</p>`;
  els.state.classList.remove('hidden');
  if (keepResultsHidden) els.results.innerHTML = '';
}

function resetSearch() {
  currentQuery = '';
  currentPage = 1;
  els.stats.textContent = 'Enter a query to search the index.';
  els.queryPill.classList.add('hidden');
  els.results.innerHTML = '';
  els.pagination.classList.add('hidden');
  showState('empty', 'Ready to search', 'Results will appear here with cached snapshots when index data is available.');
}

function openSnapshot(encodedUrl) {
  const decodedUrl = safeDecode(encodedUrl);
  els.snapshotUrl.textContent = decodedUrl || 'Cached page';
  els.snapshotLoading.classList.remove('hidden');
  els.snapshotFrame.src = `/api/snapshot?url=${encodedUrl}&word=${encodeURIComponent(currentQuery)}`;
  els.overlay.classList.remove('hidden');
  document.body.style.overflow = 'hidden';
  els.snapshotClose.focus();
}

function closeSnapshot() {
  els.overlay.classList.add('hidden');
  els.snapshotFrame.src = 'about:blank';
  els.snapshotUrl.textContent = 'Loading snapshot...';
  document.body.style.overflow = '';
}

function updateUrl(query) {
  const url = new URL(window.location);
  url.searchParams.set('q', query);
  window.history.pushState({}, '', url);
}

function sanitizeSnippet(snippet) {
  const allowed = new Set(['MARK']);
  const template = document.createElement('template');
  template.innerHTML = snippet;

  const walk = (node) => {
    [...node.childNodes].forEach((child) => {
      if (child.nodeType === Node.ELEMENT_NODE) {
        if (!allowed.has(child.tagName)) {
          child.replaceWith(document.createTextNode(child.textContent || ''));
          return;
        }
        [...child.attributes].forEach((attribute) => child.removeAttribute(attribute.name));
      }
      walk(child);
    });
  };

  walk(template.content);
  return template.innerHTML;
}

function stateIcon(kind) {
  if (kind === 'error') {
    return '<svg viewBox="0 0 24 24" focusable="false"><path d="M12 9v4"></path><path d="M12 17h.01"></path><path d="M10.3 3.9 1.8 18a2 2 0 0 0 1.7 3h17a2 2 0 0 0 1.7-3L13.7 3.9a2 2 0 0 0-3.4 0Z"></path></svg>';
  }

  if (kind === 'loading') {
    return '<svg viewBox="0 0 24 24" focusable="false"><path d="M21 12a9 9 0 1 1-6.2-8.6"></path></svg>';
  }

  return '<svg viewBox="0 0 24 24" focusable="false"><path d="M4 7h16"></path><path d="M4 12h10"></path><path d="M4 17h7"></path></svg>';
}

function getHost(url) {
  try {
    return new URL(url).host;
  } catch {
    return '';
  }
}

function safeDecode(value) {
  try {
    return decodeURIComponent(value || '');
  } catch {
    return value || '';
  }
}

function escapeHtml(value) {
  const div = document.createElement('div');
  div.textContent = String(value);
  return div.innerHTML;
}

function formatNumber(value) {
  return new Intl.NumberFormat().format(value);
}

function formatSize(bytes) {
  const size = Number(bytes);
  if (!Number.isFinite(size) || size < 0) return '';
  if (size < 1024) return `${size} B`;
  if (size < 1024 * 1024) return `${(size / 1024).toFixed(1)} KB`;
  return `${(size / (1024 * 1024)).toFixed(1)} MB`;
}
