package io.github.shadesofdeath.shadetube;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.view.ViewGroup;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.Toast;

import org.json.JSONObject;

// Dedicated WebView process and profile. No cookie access, JS bridge or request interception.
public final class SpotifyActivity extends Activity {
    private static final String HOME = "https://open.spotify.com/";
    private static boolean initialized;
    private WebView web;
    private boolean ru;

    private void button(LinearLayout bar, String text, Runnable click) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(13);
        b.setPadding(0, 0, 0, 0);
        b.setOnClickListener(v -> click.run());
        bar.addView(b, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
    }

    private static boolean allowed(Uri uri) {
        String host = uri.getHost();
        return "https".equals(uri.getScheme()) && host != null &&
                (host.equals("spotify.com") || host.endsWith(".spotify.com"));
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        if (!initialized) {
            WebView.setDataDirectorySuffix("spotify");
            initialized = true;
        }
        ru = "ru".equals(java.util.Locale.getDefault().getLanguage());
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setFitsSystemWindows(true);
        LinearLayout bar = new LinearLayout(this);
        web = new WebView(this);
        web.getSettings().setJavaScriptEnabled(true);
        web.getSettings().setDomStorageEnabled(true);
        web.getSettings().setAllowFileAccess(false);
        web.getSettings().setAllowContentAccess(false);
        web.setWebViewClient(new WebViewClient() {
            @Override public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                if (!request.isForMainFrame() || allowed(request.getUrl())) return false;
                Toast.makeText(SpotifyActivity.this, ru ? "Используйте вход на сайте Spotify" :
                        "Use Spotify's own sign-in", Toast.LENGTH_SHORT).show();
                return true;
            }
        });
        button(bar, "Spotify", () -> web.loadUrl(HOME));
        button(bar, ru ? "Для вас" : "For you", () -> web.loadUrl(HOME + "genre/made-for-x-hub"));
        button(bar, ru ? "Импорт" : "Import", this::importList);
        button(bar, "✕", this::finish);
        root.addView(bar);
        root.addView(web, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(root);
        web.loadUrl(HOME);
    }

    // Only on explicit Import, read song labels and Spotify IDs rendered on a music page.
    // The consent dialog in ShadeTube shows the actual count before matching.
    private void importList() {
        web.evaluateJavascript("""
            (() => {
              if (location.origin !== 'https://open.spotify.com') return null;
              const page = location.pathname.match(/^\\/(?:intl-[^/]+\\/)?(playlist|album|collection)\\/([a-zA-Z0-9]+)\\/?$/);
              if (!page) return null;
              const root = document.querySelector('main') || document;
              const title = root.querySelector('h1')?.innerText || 'Spotify';
              const items = [], seen = new Set();
              for (const link of root.querySelectorAll('a[href*="/track/"]')) {
                const id = link.pathname.match(/\\/track\\/([a-zA-Z0-9]{22})$/)?.[1];
                const row = link.closest('[data-testid="tracklist-row"],[role="row"],li,[data-testid="track-row"]');
                const name = link.innerText.trim();
                if (!row || !id || !name || seen.has(id)) continue;
                seen.add(id);
                const artist = [...row.querySelectorAll('a[href*="/artist/"]')].map(a=>a.innerText).filter(Boolean).join(', ');
                items.push({track:{trackName:name.slice(0,250),artistName:artist.slice(0,250),trackUri:'spotify:track:'+id}});
                if (items.length >= 250) break;
              }
              return {playlists:[{name:title.slice(0,200),items}], type:page[1], id:page[2]};
            })()
            """, value -> {
            try {
                JSONObject data = new JSONObject(value);
                int n = data.getJSONArray("playlists").getJSONObject(0).getJSONArray("items").length();
                String type = data.getString("type"), id = data.getString("id");
                Intent result = new Intent();
                if (n > 0 && value.length() < 200000) result.putExtra("list", value);
                else if (type.equals("playlist") && id.matches("[a-zA-Z0-9]{22}"))
                    result.putExtra("link", HOME + "playlist/" + id);
                else throw new IllegalArgumentException();
                setResult(RESULT_OK, result);
                finish();
            } catch (Exception e) {
                Toast.makeText(this, ru ? "Откройте подборку и дождитесь появления треков" :
                        "Open a playlist and wait for its tracks", Toast.LENGTH_LONG).show();
            }
        });
    }

    @Override public void onBackPressed() {
        if (web.canGoBack()) web.goBack();
        else finish();
    }
    @Override protected void onDestroy() {
        ((ViewGroup)web.getParent()).removeView(web);
        web.destroy();
        super.onDestroy();
    }
}
