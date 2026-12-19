// Accessible categorical palette for chunk coloring (readable on dark bg).
export const CHUNK_COLORS = [
  '#4f9dff', '#ff8f4f', '#42c98a', '#c06bff',
  '#ffd24f', '#ff6b8b', '#4fd6ff', '#a3e635',
  '#f472b6', '#38bdf8', '#fb923c', '#34d399',
];

export const chunkColor = (i: number) => CHUNK_COLORS[i % CHUNK_COLORS.length];

export function formatSize(bytes: number): string {
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
  return `${(bytes / (1024 * 1024)).toFixed(2)} MB`;
}

export const shortHash = (h: string, n = 8) => (h.length <= n ? h : h.slice(0, n));

// Map a ring angle in [0,1) to screen coordinates on a circle, starting at top
// and going clockwise (matches the ring's ascending successor order visually).
export function ringXY(angle01: number, cx: number, cy: number, r: number) {
  const theta = angle01 * 2 * Math.PI - Math.PI / 2;
  return { x: cx + r * Math.cos(theta), y: cy + r * Math.sin(theta) };
}
