import { StrictMode } from "react";
import { createRoot } from "react-dom/client";

import App from "./App";
import { InputDebug } from "./components/InputDebug";
import { initializeControllerMode } from "./lib/controller";
import "./index.css";

initializeControllerMode();

createRoot(document.getElementById("root")!).render(
  <StrictMode>
    <App />
    <InputDebug />
  </StrictMode>,
);
