use axum::{
    body::Bytes,
    extract::Path,
    http::{header, StatusCode},
    response::IntoResponse,
    routing::{get, post},
    Json, Router,
};
use serde::{Deserialize, Serialize};

#[derive(Serialize)]
struct User {
    id: String,
    name: String,
}

#[derive(Deserialize, Serialize)]
struct EchoBody {
    message: String,
}

async fn hello() -> impl IntoResponse {
    (
        StatusCode::OK,
        [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
        "Hello, World!",
    )
}

async fn get_user(Path(id): Path<String>) -> Json<User> {
    let name = format!("user {id}");
    Json(User { id, name })
}

async fn echo(body: Bytes) -> impl IntoResponse {
    match serde_json::from_slice::<EchoBody>(&body) {
        Ok(parsed) => Json(EchoBody { message: parsed.message }).into_response(),
        Err(e) => (
            StatusCode::BAD_REQUEST,
            [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
            format!("bad json: {e}"),
        )
            .into_response(),
    }
}

fn main() {
    let mut builder = tokio::runtime::Builder::new_multi_thread();
    builder.enable_all();
    if let Ok(val) = std::env::var("TOKIO_WORKER_THREADS") {
        if let Ok(n) = val.parse::<usize>() {
            if n > 0 {
                builder.worker_threads(n);
            }
        }
    }
    let rt = builder.build().expect("tokio runtime");
    rt.block_on(async {
        let port = std::env::var("PORT").unwrap_or_else(|_| "8084".to_string());
        let app = Router::new()
            .route("/", get(hello))
            .route("/users/:id", get(get_user))
            .route("/echo", post(echo));
        let listener = tokio::net::TcpListener::bind(format!("127.0.0.1:{port}"))
            .await
            .expect("bind");
        axum::serve(listener, app).await.expect("serve");
    });
}
