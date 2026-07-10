const RESULTS_PER_PAGE = 20;
const MAX_QUERY_LENGTH = 200;

let currentQuery = '';
let currentPage = 1;
let activeSearchController = null;
let searchRequestId = 0;
let snapshotTrigger = null;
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
    background: document.querySelectorAll('.topbar, main, .site-footer'),
  };

  els.input.focus();

  els.form.addEventListener('submit', async (event) => {
    event.preventDefault();
    const query = normalizeQuery(els.input.value);
    if (!query) return;

    els.input.value = query;
    currentQuery = query;
    currentPage = 1;
    updateUrl(query, 1);
    await doSearch(query, 1);
  });

  els.pagination.addEventListener('click', (event) => {
    const link = event.target.closest('.page-link');
    if (!link) return;

    event.preventDefault();
    const page = Number.parseInt(link.dataset.page, 10);
    if (!page || page === currentPage) return;

    currentPage = page;
    updateUrl(currentQuery, page);
    doSearch(currentQuery, page);
    els.resultsPanel.scrollIntoView({ behavior: 'smooth', block: 'start' });
  });

  els.results.addEventListener('click', (event) => {
    const link = event.target.closest('.snapshot-link');
    if (!link) return;

    event.preventDefault();
    openSnapshot(link.dataset.url, link);
  });

  els.snapshotClose.addEventListener('click', closeSnapshot);
  els.snapshotFrame.addEventListener('load', () => {
    els.snapshotLoading.classList.add('hidden');
    try {
      els.snapshotFrame.contentDocument.addEventListener('keydown', (event) => {
        if (event.key === 'Escape') {
          event.preventDefault();
          closeSnapshot();
        }
      });
    } catch {
      // The snapshot endpoint is same-origin; ignore access failures defensively.
    }
  });

  document.addEventListener('keydown', (event) => {
    if (event.key === 'Escape' && !els.overlay.classList.contains('hidden')) {
      event.preventDefault();
      closeSnapshot();
    }
  });

  window.addEventListener('popstate', () => {
    const { query, page } = getUrlSearchState();
    els.input.value = query;
    currentQuery = query;
    currentPage = page;
    if (query) doSearch(query, page);
    else resetSearch();
  });

  const { query: initialQuery, page: initialPage } = getUrlSearchState();
  if (initialQuery) {
    els.input.value = initialQuery;
    currentQuery = initialQuery;
    currentPage = initialPage;
    doSearch(initialQuery, initialPage);
  }
});

async function doSearch(query, page) {
  if (activeSearchController) activeSearchController.abort();

  const controller = new AbortController();
  const requestId = ++searchRequestId;
  activeSearchController = controller;
  setLoading(query);

  try {
    const response = await fetch(`/api/search?q=${encodeURIComponent(query)}&p=${page}`, {
      signal: controller.signal,
    });
    if (requestId !== searchRequestId) return;

    if (!response.ok) {
      let errorData = null;
      try {
        errorData = await response.json();
      } catch {
        // Keep the HTTP fallback for non-JSON proxy/server errors.
      }
      if (requestId !== searchRequestId) return;
      if (errorData?.code === 'INDEX_NOT_READY') {
        showSearchError('请先构建索引并重启搜索服务。', '索引未就绪', '索引尚未就绪。');
      } else {
        showSearchError(`服务器返回 HTTP ${response.status}。`);
      }
      return;
    }

    const data = await response.json();
    if (requestId !== searchRequestId) return;
    renderSearchData(data, query, page);
  } catch (error) {
    if (error.name === 'AbortError' || requestId !== searchRequestId) return;
    showSearchError(error.message || '无法连接到搜索服务器。');
  } finally {
    if (requestId === searchRequestId) {
      activeSearchController = null;
      setSearchBusy(false);
    }
  }
}

function renderSearchData(data, query, page) {
  const total = Number(data.total || 0);
  const elapsed = Number(data.time_ms || 0);
  const totalPages = Math.ceil(total / RESULTS_PER_PAGE);
  if (totalPages === 0 && page > 1) {
    currentPage = 1;
    page = 1;
    updateUrl(query, 1, true);
  }
  if (totalPages > 0 && page > totalPages) {
    currentPage = totalPages;
    updateUrl(query, totalPages, true);
    doSearch(query, totalPages);
    return;
  }

  const start = total ? (page - 1) * RESULTS_PER_PAGE + 1 : 0;
  const end = Math.min(page * RESULTS_PER_PAGE, total);

  els.stats.textContent = total
    ? `${start}-${end} / ${formatNumber(total)} 条结果，耗时 ${elapsed.toFixed(1)} ms`
    : `未找到 "${query}" 的相关结果`;

  showQueryPill(query);

  if (data.results && data.results.length > 0) {
    els.state.classList.add('hidden');
    els.results.innerHTML = data.results
      .map((result, index) => renderResult(result, start + index))
      .join('');
  } else {
    els.results.innerHTML = '';
    showState('empty', '未找到匹配页面', '尝试更宽泛的关键词，或者先用爬取数据构建索引。', false);
  }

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
  const navigationUrl = safeNavigationUrl(rawUrl);
  const href = escapeAttribute(navigationUrl || '#');
  const urlTitle = escapeAttribute(rawUrl);
  const title = escapeHtml(result.title || rawUrl || '(no title)');
  const snippet = sanitizeSnippet(result.snippet || '该页面无可用预览文本。');
  const size = result.size ? `<span>${formatSize(result.size)}</span>` : '';
  const host = escapeHtml(getHost(rawUrl) || rawUrl);
  const titleMarkup = navigationUrl
    ? `<a href="${href}" target="_blank" rel="noopener noreferrer">${title}</a>`
    : `<span class="result-title-text">${title}</span>`;

  return `
    <li class="result-item">
      <div class="result-kicker">
        <span class="result-rank">${rank}</span>
        <span class="result-url" title="${urlTitle}">${host}</span>
      </div>
      <div class="result-title">
        ${titleMarkup}
      </div>
      <div class="result-snippet">${snippet}</div>
      <div class="result-meta">
        <a href="#" class="snapshot-link" data-url="${escapeAttribute(encodeURIComponent(rawUrl))}">缓存快照</a>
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
    parts.push(`<a href="#" class="page-link" data-page="${current - 1}">上一页</a>`);
  }

  for (let page = start; page <= end; page++) {
    if (page === current) {
      parts.push(`<span class="current" aria-current="page">${page}</span>`);
    } else {
      parts.push(`<a href="#" class="page-link" data-page="${page}">${page}</a>`);
    }
  }

  if (current < total) {
    parts.push(`<a href="#" class="page-link" data-page="${current + 1}">下一页</a>`);
  }

  return parts.join('');
}

function setLoading(query) {
  setSearchBusy(true);
  els.results.innerHTML = '';
  els.pagination.classList.add('hidden');
  els.pagination.innerHTML = '';
  showQueryPill(query);
  els.stats.textContent = '正在搜索本地索引...';
  showState('loading', '搜索索引中', '正在查找匹配的文档和缓存元数据。', true);
}

function setSearchBusy(isBusy) {
  els.submit.disabled = isBusy;
  els.submit.textContent = isBusy ? '搜索中...' : '搜索';
  els.resultsPanel.setAttribute('aria-busy', String(isBusy));
}

function showQueryPill(query) {
  els.queryPill.textContent = query;
  els.queryPill.title = query;
  els.queryPill.classList.remove('hidden');
}

function showSearchError(message, title = '搜索失败', stats = '搜索失败，请稍后重试。') {
  els.stats.textContent = stats;
  showState('error', title, message);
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
  searchRequestId++;
  if (activeSearchController) activeSearchController.abort();
  activeSearchController = null;

  currentQuery = '';
  currentPage = 1;
  setSearchBusy(false);
  els.stats.textContent = '输入关键词开始搜索。';
  els.queryPill.textContent = '';
  els.queryPill.removeAttribute('title');
  els.queryPill.classList.add('hidden');
  els.results.innerHTML = '';
  els.pagination.classList.add('hidden');
  els.pagination.innerHTML = '';
  showState('empty', '准备搜索', '索引数据就绪后，搜索结果和缓存快照将在此显示。');
}

function openSnapshot(encodedUrl, trigger) {
  const decodedUrl = safeDecode(encodedUrl);
  snapshotTrigger = trigger;
  els.snapshotUrl.textContent = decodedUrl || '缓存页面';
  els.snapshotLoading.classList.remove('hidden');
  els.snapshotFrame.src = `/api/snapshot?url=${encodedUrl}&word=${encodeURIComponent(currentQuery)}`;
  els.overlay.classList.remove('hidden');
  els.background.forEach((element) => { element.inert = true; });
  document.body.style.overflow = 'hidden';
  els.snapshotClose.focus();
}

function closeSnapshot() {
  const trigger = snapshotTrigger;
  snapshotTrigger = null;
  els.overlay.classList.add('hidden');
  els.background.forEach((element) => { element.inert = false; });
  els.snapshotFrame.src = 'about:blank';
  els.snapshotUrl.textContent = '正在加载快照...';
  document.body.style.overflow = '';

  if (trigger && trigger.isConnected) trigger.focus();
  else els.input.focus();
}

function updateUrl(query, page, replace = false) {
  const url = new URL(window.location);
  url.searchParams.set('q', query);
  if (page > 1) url.searchParams.set('p', String(page));
  else url.searchParams.delete('p');
  const method = replace ? 'replaceState' : 'pushState';
  window.history[method]({}, '', url);
}

function getUrlSearchState() {
  const params = new URLSearchParams(window.location.search);
  const query = normalizeQuery(params.get('q') || '');
  const page = Number(params.get('p'));
  return {
    query,
    page: Number.isSafeInteger(page) && page > 0 && page <= 2147483647 ? page : 1,
  };
}

function normalizeQuery(value) {
  return String(value || '').trim().slice(0, MAX_QUERY_LENGTH);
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

function escapeAttribute(value) {
  const replacements = {
    '&': '&amp;',
    '<': '&lt;',
    '>': '&gt;',
    '"': '&quot;',
    "'": '&#39;',
  };
  return String(value).replace(/[&<>"']/g, (character) => replacements[character]);
}

function safeNavigationUrl(value) {
  try {
    const url = new URL(String(value));
    return url.protocol === 'http:' || url.protocol === 'https:' ? url.href : '';
  } catch {
    return '';
  }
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
