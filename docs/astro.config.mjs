// @ts-check
import starlight from "@astrojs/starlight";
import { defineConfig } from "astro/config";

export default defineConfig({
  site: "https://mikrosuite.com",
  base: "/mikro/docs",
  integrations: [
    starlight({
      title: "Mikro Docs",
      description:
        "Documentation for Mikro, a minimal, zero-dependency ECMAScript runtime that runs your Node bundle as a single ~1.5 MB static binary.",
      favicon: "/favicon.svg",
      customCss: ["./src/styles/custom.css"],
      social: [
        {
          icon: "github",
          label: "GitHub",
          href: "https://github.com/mikaelvesavuori/mikro",
        },
      ],
      sidebar: [
        {
          label: "Getting Started",
          items: [
            { label: "What is Mikro?", slug: "getting-started/what-is-mikro" },
            { label: "The 60-second tour", slug: "getting-started/tour" },
            { label: "Run your own app", slug: "getting-started/run-your-app" },
          ],
        },
        {
          label: "Guides",
          items: [
            { label: "Testing your app on Mikro", slug: "guides/testing-your-bundle" },
          ],
        },
        {
          label: "Reference",
          items: [
            { label: "What mikro supports", slug: "reference/supported" },
            { label: "Benchmarks", slug: "reference/benchmarks" },
            { label: "Mikro vs Node, and vs QuickJS", slug: "reference/comparison" },
          ],
        },
        {
          label: "Integration",
          items: [
            { label: "Example App API", slug: "integrations/example-app-api" },
          ],
        },
        {
          label: "Repository",
          items: [
            {
              label: "The exclusion list of record (README)",
              link: "https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run",
              attrs: { target: "_blank" },
            },
            {
              label: "Deviations index",
              link: "https://github.com/mikaelvesavuori/mikro/blob/main/docs/deviations.md",
              attrs: { target: "_blank" },
            },
          ],
        },
      ],
    }),
  ],
});
