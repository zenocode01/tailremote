export function el(tag, text, css) {
  const node = document.createElement(tag);
  if (text !== undefined && text !== null) node.textContent = text;
  if (css) node.className = css;
  return node;
}

export function statusWriter(node) {
  return (message, isError = false) => {
    node.textContent = message || '';
    node.classList.toggle('error', Boolean(isError));
    node.hidden = !message;
  };
}
